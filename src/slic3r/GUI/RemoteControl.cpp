#include "RemoteControl.hpp"

#include "GUI_App.hpp"
#include "MainFrame.hpp"

#include "libslic3r/Utils.hpp"

#include <boost/log/trivial.hpp>

#ifdef _WIN32

namespace Slic3r { namespace GUI { namespace RemoteControl {
void start() {}
void stop() {}
bool command_running() { return false; }
bool inside_command_dialog() { return false; }
}}} // namespace Slic3r::GUI::RemoteControl

#else

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

using json  = nlohmann::json;
using Clock = std::chrono::steady_clock;

namespace Slic3r { namespace GUI { namespace RemoteControl {

namespace {

constexpr size_t MaxRequestBytes  = 1 << 20;
constexpr size_t MaxClients       = 16;
constexpr int    DefaultTimeoutS  = 30;
constexpr int    MaxTimeoutS      = 600;
constexpr auto   DialogCheckEvery = std::chrono::milliseconds(500);

std::string dump(const json& j) { return j.dump(-1, ' ', false, json::error_handler_t::replace); }

std::string make_error(const json& id, int code, const std::string& message, const json& data = nullptr)
{
    json error{{"code", code}, {"message", message}};
    if (!data.is_null())
        error["data"] = data;
    return dump({{"jsonrpc", "2.0"}, {"id", id}, {"error", error}});
}

void set_nonblocking(int fd)
{
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
}

bool same_user(int fd)
{
#ifdef __linux__
    ucred     cred{};
    socklen_t len = sizeof(cred);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 && cred.uid == getuid();
#else
    uid_t uid;
    gid_t gid;
    return getpeereid(fd, &uid, &gid) == 0 && uid == getuid();
#endif
}

// A request handed to the GUI thread. Answered exactly once, by whoever gets there first:
// the finished command, the dialog check, or the I/O thread's timeout.
struct Request
{
    int               client;
    json              id;
    std::string       method;
    json              params;
    Clock::time_point deadline;
    Clock::time_point next_dialog_check;
    std::atomic<bool> answered{false};
};
using RequestPtr = std::shared_ptr<Request>;

// Shared with callbacks still queued on the GUI thread, so it outlives the server.
struct Outbox
{
    std::mutex                               mutex;
    std::deque<std::pair<int, std::string>>  replies; // client number, line
    int                                      wake_fd{-1};
    std::atomic<bool>                        stopping{false};

    void wake()
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (wake_fd >= 0) {
            const char byte = 0;
            (void) !write(wake_fd, &byte, 1);
        }
    }
    void answer(const RequestPtr& request, std::string line)
    {
        if (request->answered.exchange(true))
            return;
        {
            std::lock_guard<std::mutex> lock(mutex);
            replies.emplace_back(request->client, std::move(line));
        }
        wake();
    }
};
using OutboxPtr = std::shared_ptr<Outbox>;

RequestPtr s_running; // GUI thread only: the command in progress, possibly inside a modal loop
bool       s_nested{false}; // GUI thread only: now running from within that loop

void run_on_gui(const RequestPtr& request, const OutboxPtr& outbox)
{
    if (outbox->stopping || request->answered) // timed out before the GUI got to it: do not act late
        return;
    const bool nested = s_running != nullptr;
    if (nested && !runs_while_busy(request->method)) {
        outbox->answer(request, make_error(request->id, Busy, "'" + s_running->method + "' is still running", top_modal_dialog()));
        return;
    }
    if (!nested)
        s_running = request;
    const ScopeGuard restore([was = s_nested] { s_nested = was; });
    s_nested = nested;
    std::string reply;
    try {
        if (wxGetApp().is_closing() || wxGetApp().is_recreating_gui() || wxGetApp().mainframe == nullptr)
            throw CommandError(Refused, "Bambu Studio is restarting its window or closing");
        reply = dump({{"jsonrpc", "2.0"}, {"id", request->id}, {"result", run_command(request->method, request->params)}});
    } catch (const CommandError& e) {
        reply = make_error(request->id, e.code, e.what(), e.data);
    } catch (const json::exception& e) {
        reply = make_error(request->id, InvalidParams, std::string("bad parameters: ") + e.what());
    } catch (const std::exception& e) {
        reply = make_error(request->id, Refused, e.what());
    }
    if (!nested)
        s_running.reset();
    outbox->answer(request, std::move(reply));
}

// Runs inside the modal loop of a blocked command and hands the question to the client.
void check_dialog_on_gui(const RequestPtr& request, const OutboxPtr& outbox)
{
    if (outbox->stopping || request->answered || s_running != request)
        return;
    const ScopeGuard restore([was = s_nested] { s_nested = was; });
    s_nested = true;
    if (const json dialog = top_modal_dialog(); !dialog.is_null())
        outbox->answer(request, make_error(request->id, NeedsAnswer, "Bambu Studio is asking a question", dialog));
}

class Server
{
public:
    bool open();
    void close();

private:
    struct Client
    {
        int         fd;
        std::string in;
        std::string out;
        bool        failed{false};
    };

    static std::string default_path();
    bool               bind_to(const std::string& path);
    void               loop();
    void               accept_client();
    void               read_client(int number, Client& client);
    void               write_client(Client& client);
    void               handle_line(int number, Client& client, const std::string& line);

    std::string             m_path;
    ino_t                   m_inode{0};
    int                     m_listen{-1};
    int                     m_wake_read{-1};
    OutboxPtr               m_outbox;
    std::thread             m_thread;
    std::map<int, Client>   m_clients;
    std::vector<RequestPtr> m_pending;
    int                     m_next_client{1};
};

std::string Server::default_path()
{
    if (const char* dir = getenv("XDG_RUNTIME_DIR"); dir && *dir)
        return std::string(dir) + "/bambu-remote.sock";
    return "/tmp/bambu-remote-" + std::to_string(getuid()) + ".sock";
}

bool Server::bind_to(const std::string& path)
{
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        BOOST_LOG_TRIVIAL(error) << "remote control: socket path is too long";
        return false;
    }
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    // Remove a socket left over from a crash, but never one that still answers or any other file.
    struct stat st{};
    if (lstat(path.c_str(), &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != getuid())
            return false;
        const int  probe = socket(AF_UNIX, SOCK_STREAM, 0);
        const bool dead  = probe >= 0 && connect(probe, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 && errno == ECONNREFUSED;
        if (probe >= 0)
            ::close(probe);
        if (!dead)
            return false;
        unlink(path.c_str());
    }

    m_listen = socket(AF_UNIX, SOCK_STREAM, 0);
    if (m_listen < 0)
        return false;
    set_nonblocking(m_listen);
    // Nobody can connect before listen(), so tightening the mode in between leaves no gap.
    if (bind(m_listen, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || chmod(path.c_str(), 0600) != 0 || listen(m_listen, 8) != 0) {
        BOOST_LOG_TRIVIAL(error) << "remote control: cannot listen: " << strerror(errno);
        ::close(m_listen);
        m_listen = -1;
        return false;
    }
    m_path = path;
    if (lstat(path.c_str(), &st) == 0)
        m_inode = st.st_ino;
    return true;
}

bool Server::open()
{
    const char* env = getenv("BAMBU_REMOTE_SOCK");
    if (env && *env) {
        if (std::string(env) == "off" || !bind_to(env))
            return false;
    } else if (const std::string path = default_path(); !bind_to(path)) {
        if (!bind_to(path.substr(0, path.size() - 5) + "-" + std::to_string(getpid()) + ".sock"))
            return false;
    }

    int fds[2];
    if (pipe(fds) != 0) {
        ::close(m_listen);
        unlink(m_path.c_str());
        return false;
    }
    set_nonblocking(fds[0]);
    set_nonblocking(fds[1]);
    m_wake_read       = fds[0];
    m_outbox          = std::make_shared<Outbox>();
    m_outbox->wake_fd = fds[1];
    m_thread          = std::thread([this] { loop(); });
    BOOST_LOG_TRIVIAL(info) << "remote control: listening";
    return true;
}

void Server::close()
{
    m_outbox->stopping = true;
    m_outbox->wake();
    m_thread.join();
    {
        std::lock_guard<std::mutex> lock(m_outbox->mutex);
        ::close(m_outbox->wake_fd);
        m_outbox->wake_fd = -1;
    }
    ::close(m_wake_read);
    // Only remove our own socket: another instance may have replaced it.
    struct stat st{};
    if (lstat(m_path.c_str(), &st) == 0 && st.st_ino == m_inode)
        unlink(m_path.c_str());
    BOOST_LOG_TRIVIAL(info) << "remote control: stopped";
}

void Server::accept_client()
{
    const int fd = accept(m_listen, nullptr, nullptr);
    if (fd < 0)
        return;
    if (!same_user(fd) || m_clients.size() >= MaxClients) {
        ::close(fd);
        return;
    }
    set_nonblocking(fd);
    m_clients[m_next_client++] = Client{fd};
}

void Server::handle_line(int number, Client& client, const std::string& line)
{
    const json message = json::parse(line, nullptr, false);
    if (message.is_discarded()) {
        client.out += make_error(nullptr, ParseError, "not valid JSON") + "\n";
        return;
    }
    const json id = message.is_object() && message.contains("id") ? message["id"] : json(nullptr);
    if (!message.is_object() || !message.contains("method") || !message["method"].is_string()) {
        client.out += make_error(id, InvalidRequest, "expected {\"id\", \"method\", \"params\"}") + "\n";
        return;
    }
    auto request    = std::make_shared<Request>();
    request->client = number;
    request->id     = id;
    request->method = message["method"].get<std::string>();
    request->params = message.contains("params") && !message["params"].is_null() ? message["params"] : json::object();
    if (!request->params.is_object()) {
        client.out += make_error(id, InvalidParams, "params must be an object") + "\n";
        return;
    }
    int timeout = DefaultTimeoutS;
    if (const auto it = message.find("timeout"); it != message.end() && it->is_number())
        timeout = static_cast<int>(std::clamp(it->get<double>(), 1., double(MaxTimeoutS)));
    request->deadline          = Clock::now() + std::chrono::seconds(timeout);
    request->next_dialog_check = Clock::now() + DialogCheckEvery;
    m_pending.push_back(request);
    wxGetApp().CallAfter([request, outbox = m_outbox] { run_on_gui(request, outbox); });
}

void Server::read_client(int number, Client& client)
{
    char buffer[16384];
    for (;;) {
        const ssize_t got = read(client.fd, buffer, sizeof(buffer));
        if (got > 0) {
            client.in.append(buffer, got);
            if (client.in.size() > MaxRequestBytes) {
                client.failed = true;
                return;
            }
            continue;
        }
        if (got < 0 && errno == EINTR)
            continue;
        if (got == 0 || (errno != EAGAIN && errno != EWOULDBLOCK))
            client.failed = true;
        break;
    }
    size_t start = 0;
    for (size_t end; (end = client.in.find('\n', start)) != std::string::npos; start = end + 1)
        if (end > start)
            handle_line(number, client, client.in.substr(start, end - start));
    client.in.erase(0, start);
}

void Server::write_client(Client& client)
{
    while (!client.out.empty()) {
#ifdef MSG_NOSIGNAL
        const ssize_t sent = send(client.fd, client.out.data(), client.out.size(), MSG_NOSIGNAL);
#else
        const ssize_t sent = send(client.fd, client.out.data(), client.out.size(), 0);
#endif
        if (sent > 0)
            client.out.erase(0, sent);
        else if (sent < 0 && errno == EINTR)
            continue;
        else {
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                client.failed = true;
            return;
        }
    }
}

void Server::loop()
{
    while (!m_outbox->stopping) {
        std::vector<pollfd> fds{{m_listen, POLLIN, 0}, {m_wake_read, POLLIN, 0}};
        std::vector<int>    numbers;
        for (const auto& [number, client] : m_clients) {
            fds.push_back({client.fd, short(client.out.empty() ? POLLIN : POLLIN | POLLOUT), 0});
            numbers.push_back(number);
        }
        poll(fds.data(), fds.size(), m_pending.empty() ? -1 : 100);
        if (m_outbox->stopping)
            break;

        if (fds[1].revents) {
            char drain[64];
            while (read(m_wake_read, drain, sizeof(drain)) > 0) {}
        }
        if (fds[0].revents & POLLIN)
            accept_client();
        for (size_t i = 0; i < numbers.size(); ++i)
            if (fds[i + 2].revents & (POLLIN | POLLHUP | POLLERR))
                read_client(numbers[i], m_clients.at(numbers[i]));

        const auto now = Clock::now();
        for (const RequestPtr& request : m_pending) {
            if (request->answered)
                continue;
            if (now >= request->deadline)
                m_outbox->answer(request, make_error(request->id, Timeout, "no answer from the Bambu Studio window in time (it may still finish '" + request->method + "')"));
            else if (now >= request->next_dialog_check) {
                request->next_dialog_check = now + DialogCheckEvery;
                wxGetApp().CallAfter([request, outbox = m_outbox] { check_dialog_on_gui(request, outbox); });
            }
        }
        m_pending.erase(std::remove_if(m_pending.begin(), m_pending.end(), [](const RequestPtr& r) { return r->answered.load(); }), m_pending.end());

        std::deque<std::pair<int, std::string>> replies;
        {
            std::lock_guard<std::mutex> lock(m_outbox->mutex);
            replies.swap(m_outbox->replies);
        }
        for (auto& [number, line] : replies)
            if (const auto it = m_clients.find(number); it != m_clients.end())
                it->second.out += line + "\n";

        for (auto it = m_clients.begin(); it != m_clients.end();) {
            write_client(it->second);
            if (!it->second.failed) {
                ++it;
                continue;
            }
            ::close(it->second.fd);
            it = m_clients.erase(it);
            if (m_clients.empty())
                wxGetApp().CallAfter([outbox = m_outbox] {
                    if (!outbox->stopping)
                        client_disconnected();
                });
        }
    }
    for (const auto& [number, client] : m_clients)
        ::close(client.fd);
    m_clients.clear();
    ::close(m_listen);
}

std::unique_ptr<Server> s_server;

} // namespace

bool command_running() { return s_running != nullptr; }
bool inside_command_dialog() { return s_nested; }

void start()
{
    if (s_server) // the main window was recreated (language change)
        return;
    auto server = std::make_unique<Server>();
    if (server->open())
        s_server = std::move(server);
}

void stop()
{
    if (!s_server)
        return;
    shutdown_commands();
    s_server->close();
    s_server.reset();
}

}}} // namespace Slic3r::GUI::RemoteControl

#endif
