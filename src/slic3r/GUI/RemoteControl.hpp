#ifndef slic3r_GUI_RemoteControl_hpp_
#define slic3r_GUI_RemoteControl_hpp_

#include <nlohmann/json.hpp>

#include <stdexcept>
#include <string>

namespace Slic3r { namespace GUI {

// Local control socket: lets a command line client inspect and drive the running application.
//
// Transport: Unix domain socket, mode 0600, same user only. Newline-delimited JSON-RPC 2.0.
//   path: $BAMBU_REMOTE_SOCK ("off" disables), else $XDG_RUNTIME_DIR/bambu-remote.sock.
//   If another live instance owns the default path, bambu-remote-<pid>.sock is used instead.
//
// One I/O thread owns all sockets and never waits for the GUI; every method runs on the GUI thread
// through CallAfter. A method that opens a modal dialog is answered early with the dialog's text,
// so a client never hangs on a question only the user can see.
namespace RemoteControl {

void start(); // GUI thread, once the main window is ready
void stop();  // GUI thread; joins the I/O thread and removes the socket

enum ErrorCode {
    ParseError     = -32700,
    InvalidRequest = -32600,
    MethodNotFound = -32601,
    InvalidParams  = -32602,
    Refused        = -32000, // not possible or not allowed in the current state
    NeedsAnswer    = -32001, // a dialog is waiting; data = {title, text, buttons, answerable}
    Busy           = -32002, // another remote command is still running
    Timeout        = -32003,
};

struct CommandError : std::runtime_error
{
    CommandError(int code, const std::string& message, nlohmann::json data = nullptr)
        : std::runtime_error(message), code(code), data(std::move(data)) {}
    int            code;
    nlohmann::json data;
};

// Implemented in RemoteCommands.cpp; GUI thread only.
nlohmann::json run_command(const std::string& method, const nlohmann::json& params);
bool           command_running();       // implemented in RemoteControl.cpp
bool           inside_command_dialog(); // called from the modal loop of a dialog a command raised; implemented in RemoteControl.cpp
bool           runs_while_busy(const std::string& method); // answers even while another command is in progress
nlohmann::json top_modal_dialog();                         // null if none
void           client_disconnected();                      // drops a dry-run print session nobody is reading
void           shutdown_commands();

} // namespace RemoteControl
}} // namespace Slic3r::GUI

#endif
