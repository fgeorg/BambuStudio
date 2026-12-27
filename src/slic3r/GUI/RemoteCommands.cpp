// The commands behind the control socket (see RemoteControl.hpp). Everything here runs on the GUI thread.
#include "RemoteControl.hpp"

#include "libslic3r_version.h"
#include "libslic3r/Print.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/GCode/GCodeProcessor.hpp"

#include "Camera.hpp"
#include "DeviceManager.hpp"
#include "DeviceCore/DevBed.h"
#include "DeviceCore/DevChamber.h"
#include "DeviceCore/DevExtruderSystem.h"
#include "DeviceCore/DevFilaSystem.h"
#include "DeviceCore/DevHMS.h"
#include "DeviceCore/DevHMSQuery.h"
#include "DeviceCore/DevManager.h"
#include "GLCanvas3D.hpp"
#include "GLToolbar.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "MainFrame.hpp"
#include "Notebook.hpp"
#include "NotificationManager.hpp"
#include "PartPlate.hpp"
#include "Plater.hpp"
#include "ReleaseNote.hpp"
#include "SelectMachine.hpp"
#include "Tab.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/ComboBox.hpp"

#include <boost/algorithm/string.hpp>
#include <boost/filesystem.hpp>

#include <wx/html/htmlwin.h>
#include <wx/image.h>
#include <wx/progdlg.h>
#include <wx/stdpaths.h>
#include <wx/utils.h>
#include <wx/weakref.h>

#include <functional>
#include <map>

namespace fs = boost::filesystem;
using json   = nlohmann::json;

namespace Slic3r { namespace GUI {

using RemoteControl::CommandError;
using RemoteControl::InvalidParams;
using RemoteControl::NeedsAnswer;
using RemoteControl::Refused;

namespace {

Plater&       plater() { return *wxGetApp().plater(); }
PresetBundle& presets() { return *wxGetApp().preset_bundle; }
PartPlateList& plates() { return plater().get_partplate_list(); }

std::string u8(const wxString& s) { return into_u8(s); }
double      round_to(double v, double step) { return std::round(v / step) * step; }

[[noreturn]] void refuse(const std::string& why) { throw CommandError(Refused, why); }
[[noreturn]] void bad_params(const std::string& why) { throw CommandError(InvalidParams, why); }

// ---------------------------------------------------------------- dialogs

wxDialog* find_modal_dialog()
{
    // Newest last; the innermost modal loop belongs to the newest dialog.
    for (auto node = wxTopLevelWindows.GetLast(); node; node = node->GetPrevious()) {
        auto dialog = dynamic_cast<wxDialog*>(node->GetData());
        if (dialog && dialog->IsModal() && dialog->IsShown() && !dynamic_cast<wxGenericProgressDialog*>(dialog))
            return dialog;
    }
    return nullptr;
}

void collect_controls(wxWindow* parent, std::vector<std::string>& texts, std::vector<wxWindow*>& buttons)
{
    for (wxWindow* child : parent->GetChildren()) {
        if (!child->IsShown() || child->IsTopLevel())
            continue;
        std::string text;
        if (dynamic_cast<Button*>(child) || dynamic_cast<wxButton*>(child)) {
            if (!child->GetLabel().empty())
                buttons.push_back(child);
        } else if (auto html = dynamic_cast<wxHtmlWindow*>(child))
            text = u8(html->ToText());
        else if (auto label = dynamic_cast<wxStaticText*>(child))
            text = u8(label->GetLabel());
        boost::trim(text);
        if (!text.empty() && std::find(texts.begin(), texts.end(), text) == texts.end())
            texts.push_back(text);
        collect_controls(child, texts, buttons);
    }
}

std::string button_label(const wxWindow* button) { return u8(wxControl::RemoveMnemonics(button->GetLabel())); }

// A client may only answer questions its own command raised, never the user's dialogs or a print confirmation.
bool answerable(wxDialog* dialog)
{
    return RemoteControl::inside_command_dialog() && !dynamic_cast<SelectMachineDialog*>(dialog) && !dynamic_cast<ConfirmBeforeSendDialog*>(dialog);
}

json describe_dialog(wxDialog* dialog)
{
    std::vector<std::string> texts;
    std::vector<wxWindow*>   buttons;
    collect_controls(dialog, texts, buttons);
    json labels = json::array();
    for (wxWindow* button : buttons)
        if (button->IsEnabled())
            labels.push_back(button_label(button));
    return {{"title", u8(dialog->GetTitle())}, {"text", boost::join(texts, "\n")}, {"buttons", labels}, {"answerable", answerable(dialog)}};
}

// Changing anything while the user is in the middle of a dialog would act behind its back.
void require_idle_ui()
{
    if (wxDialog* dialog = find_modal_dialog())
        throw CommandError(NeedsAnswer, "a dialog is open in Bambu Studio", describe_dialog(dialog));
    if (auto* canvas = plater().get_view3D_canvas3D(); canvas && canvas->is_dragging())
        refuse("an object or gizmo is being dragged; try again after the drag");
}

json cmd_dialog(const json&)
{
    wxDialog* dialog = find_modal_dialog();
    return {{"dialog", dialog ? describe_dialog(dialog) : json(nullptr)}};
}

json cmd_dialog_answer(const json& params)
{
    const std::string wanted = params.at("button").get<std::string>();
    wxDialog*         dialog = find_modal_dialog();
    if (!dialog)
        refuse("no dialog is open");
    if (!answerable(dialog))
        refuse("this dialog was not opened by a remote command; answer it in the window");
    std::vector<std::string> texts;
    std::vector<wxWindow*>   buttons;
    collect_controls(dialog, texts, buttons);
    for (wxWindow* button : buttons)
        if (button->IsEnabled() && boost::iequals(button_label(button), wanted)) {
            wxCommandEvent click(wxEVT_BUTTON, button->GetId());
            click.SetEventObject(button);
            wxPostEvent(button, click);
            return {{"pressed", button_label(button)}};
        }
    throw CommandError(InvalidParams, "no such button", describe_dialog(dialog));
}

// ---------------------------------------------------------------- project

bool unsaved() { return !plater().up_to_date(false, false); }

std::string project_path() { return u8(plater().get_project_filename(".3mf")); }

PartPlate& plate_param(const json& params)
{
    const int index = params.contains("plate") && !params["plate"].is_null() ? params["plate"].get<int>() - 1 : plates().get_curr_plate_index();
    if (index < 0 || index >= plates().get_plate_count())
        bad_params("no such plate; there are " + std::to_string(plates().get_plate_count()));
    return *plates().get_plate(index);
}

int index_of(PartPlate& plate)
{
    for (int i = 0; i < plates().get_plate_count(); ++i)
        if (plates().get_plate(i) == &plate)
            return i;
    return -1;
}

const char* tab_name(int tab)
{
    switch (tab) {
    case MainFrame::tpHome: return "home";
    case MainFrame::tp3DEditor: return "prepare";
    case MainFrame::tpPreview: return "preview";
    case MainFrame::tpMonitor: return "device";
    case MainFrame::tpMultiDevice: return "multi-device";
    case MainFrame::tpProject: return "project";
    case MainFrame::tpCalibration: return "calibration";
    default: return "other";
    }
}

std::vector<std::string> warnings_shown(bool errors)
{
    using Level = NotificationManager::NotificationLevel;
    std::vector<std::string> out;
    for (const auto& [level, text] : plater().get_notification_manager()->get_active_warnings())
        if ((level == Level::ErrorNotificationLevel) == errors)
            out.push_back(boost::trim_copy(text));
    return out;
}

std::vector<std::string> modified_options(Preset::Type type)
{
    std::vector<std::string> keys;
    if (Tab* tab = wxGetApp().get_tab(type))
        for (const std::string& key : tab->get_presets()->current_dirty_options())
            if (!boost::ends_with(key, "_settings_id") && key != "inherits") // bookkeeping, not settings
                keys.push_back(key);
    return keys;
}

json filament_slots()
{
    json        out     = json::array();
    const auto  colours = presets().project_config.option<ConfigOptionStrings>("filament_colour");
    const auto& names   = presets().filament_presets;
    for (size_t i = 0; i < names.size(); ++i)
        out.push_back({{"slot", i + 1}, {"preset", names[i]}, {"color", colours && i < colours->values.size() ? colours->values[i] : ""}});
    return out;
}

json cmd_ping(const json&)
{
    return {{"app", SLIC3R_APP_NAME}, {"version", SLIC3R_VERSION}, {"pid", wxGetProcessId()}, {"binary", u8(wxStandardPaths::Get().GetExecutablePath())}};
}

json cmd_state(const json&)
{
    json plate_list = json::array();
    for (int i = 0; i < plates().get_plate_count(); ++i) {
        PartPlate& plate   = *plates().get_plate(i);
        json       objects = json::array();
        for (ModelObject* object : plate.get_objects_on_this_plate()) {
            int copies = 0;
            for (size_t k = 0; k < object->instances.size(); ++k)
                copies += plate.contain_instance_totally(object, int(k));
            const Vec3d size = object->instances.empty() ? Vec3d(Vec3d::Zero()) : Vec3d(object->instance_bounding_box(0).size());
            objects.push_back({{"name", object->name},
                               {"copies", std::max(copies, 1)},
                               {"size", {round_to(size.x(), .01), round_to(size.y(), .01), round_to(size.z(), .01)}},
                               {"printable", object->printable}});
        }
        plate_list.push_back({{"plate", i + 1},
                              {"name", plate.get_plate_name()},
                              {"active", i == plates().get_curr_plate_index()},
                              {"locked", plate.is_locked()},
                              {"sliced", plate.is_slice_result_valid()},
                              {"objects", objects}});
    }
    const wxDialog* dialog = find_modal_dialog();
    return {{"project", u8(plater().get_project_name())},
            {"path", project_path()},
            {"unsaved", unsaved()},
            {"gcode_only", plater().only_gcode_mode() || plater().using_exported_file()},
            {"tab", tab_name(wxGetApp().mainframe->m_tabpanel->GetSelection())},
            {"plates", plate_list},
            {"slicing", plater().is_background_process_slicing()},
            {"printer", presets().printers.get_selected_preset().name},
            {"process", presets().prints.get_selected_preset().name},
            {"modified",
             {{"printer", modified_options(Preset::TYPE_PRINTER)},
              {"process", modified_options(Preset::TYPE_PRINT)},
              {"filament", modified_options(Preset::TYPE_FILAMENT)}}},
            {"filaments", filament_slots()},
            {"errors", warnings_shown(true)},
            {"warnings", warnings_shown(false)},
            {"dialog", dialog ? describe_dialog(const_cast<wxDialog*>(dialog)) : json(nullptr)}};
}

// Same as answering "discard" to the unsaved-project and modified-presets questions.
void discard_changes()
{
    bool discarded = false;
    for (const Preset::Type type : {Preset::TYPE_PRINTER, Preset::TYPE_PRINT, Preset::TYPE_FILAMENT})
        if (Tab* tab = wxGetApp().get_tab(type); tab && tab->current_preset_is_dirty()) {
            tab->get_presets()->discard_current_changes();
            discarded = true;
        }
    if (discarded)
        wxGetApp().load_current_presets(false);
    plater().up_to_date(true, false);
    plater().up_to_date(true, true);
}

void refuse_if_unsaved(const json& params)
{
    if (params.value("force", false))
        return;
    if (unsaved())
        refuse("the current project '" + u8(plater().get_project_name()) + "' has unsaved changes (use --force to discard them)");
    if (wxGetApp().has_unsaved_preset_changes()) // since the project was loaded or saved
        refuse("the current presets have unsaved changes (use --force to discard them)");
}

void refuse_if_slicing()
{
    if (plater().is_background_process_slicing())
        refuse("slicing is in progress");
}

json load_project_file(const std::string& path)
{
    discard_changes(); // nothing to lose here: refuse_if_unsaved() ran first
    if (plater().load_project(from_u8(path)) == wxID_CANCEL)
        refuse("Bambu Studio did not open the file");
    if (plater().model().objects.empty() && !plater().only_gcode_mode() && !plater().using_exported_file())
        refuse("nothing was loaded from " + path);
    return cmd_state({});
}

json cmd_open(const json& params)
{
    const std::string path = params.at("path").get<std::string>();
    if (!fs::path(path).is_absolute() || !fs::is_regular_file(path))
        bad_params("no such file: " + path);
    if (Plater::has_html_unsafe_path_characters(path))
        refuse("Bambu Studio does not open paths containing quotes or angle brackets");
    require_idle_ui();
    refuse_if_slicing();
    const std::string ext = boost::to_lower_copy(fs::path(path).extension().string());
    if (ext == ".3mf") {
        refuse_if_unsaved(params);
        return load_project_file(path);
    }
    static const std::set<std::string> model_files{".stl", ".step", ".stp", ".obj", ".amf", ".oltp", ".svg"};
    if (!model_files.count(ext))
        bad_params("cannot open " + ext + " files");
    if (params.value("new", false)) {
        refuse_if_unsaved(params);
        discard_changes();
        plater().new_project(true, true);
    } else if (plater().only_gcode_mode() || plater().using_exported_file())
        refuse("the open file is a sliced preview; add --new to start a new project");
    wxGetApp().mainframe->select_tab(size_t(MainFrame::tp3DEditor));
    Plater::TakeSnapshot snapshot(&plater(), "Import Object"); // undoable, and marks the project as changed
    if (plater().load_files(std::vector<fs::path>{path}, LoadStrategy::LoadModel).empty())
        refuse("nothing was loaded from " + path);
    return cmd_state({});
}

json cmd_reload(const json& params)
{
    require_idle_ui();
    refuse_if_slicing();
    const std::string path = project_path();
    if (path.empty() || !fs::is_regular_file(path))
        refuse("the current project has no file on disk to reload");
    refuse_if_unsaved(params);
    const Camera camera = plater().get_camera();
    const int    plate  = plates().get_curr_plate_index();
    load_project_file(path);
    if (plate < plates().get_plate_count() && plate != plates().get_curr_plate_index())
        plater().select_plate(plate);
    plater().get_camera() = camera; // also clears the zoom-to-plate request made by loading
    plater().canvas3D()->set_as_dirty();
    return cmd_state({});
}

// The destination of save / export-gcode.
fs::path output_param(const json& params, bool gcode)
{
    const std::string path  = params.at("path").get<std::string>();
    const std::string lower = boost::to_lower_copy(path);
    if (boost::ends_with(lower, ".gcode.3mf") != gcode || !boost::ends_with(lower, ".3mf"))
        bad_params(gcode ? "the file name must end in .gcode.3mf" : "the file name must end in .3mf (use export-gcode for .gcode.3mf)");
    if (!fs::path(path).is_absolute() || !fs::is_directory(fs::path(path).parent_path()))
        bad_params("no such folder: " + fs::path(path).parent_path().string());
    if (Plater::has_html_unsafe_path_characters(path))
        refuse("Bambu Studio does not use paths containing quotes or angle brackets");
    return path;
}

void refuse_overwrite(const fs::path& path, const json& params)
{
    if (fs::exists(path) && !params.value("force", false))
        refuse(path.string() + " already exists (use --force to replace it)");
}

json cmd_save(const json& params)
{
    require_idle_ui();
    refuse_if_slicing();
    if (plater().only_gcode_mode() || plater().using_exported_file())
        refuse("the open file is a sliced preview, not a project");
    const std::string current = project_path();
    if (params.contains("path")) {
        const fs::path path = output_param(params, false);
        if (path.string() != current) {
            refuse_overwrite(path, params);
            plater().set_project_filename(from_path(path));
        }
    } else if (current.empty())
        refuse("the project has never been saved; give a path");
    if (plater().save_project(false) != wxID_YES) {
        if (!current.empty())
            plater().set_project_filename(from_u8(current));
        refuse("the project was not saved");
    }
    return {{"path", project_path()}};
}

json cmd_export_gcode(const json& params)
{
    require_idle_ui();
    refuse_if_slicing();
    const fs::path path  = output_param(params, true);
    PartPlate&     plate = plate_param(params);
    if (!plate.is_slice_result_ready_for_print())
        refuse("plate " + std::to_string(index_of(plate) + 1) + " is not sliced (run 'slice' first)");
    refuse_overwrite(path, params);
    if (plater().export_3mf(path, SaveStrategy::Silence | SaveStrategy::SplitModel | SaveStrategy::WithGcode | SaveStrategy::SkipModel, index_of(plate)) < 0)
        refuse("the export failed");
    return {{"path", path.string()}, {"plate", index_of(plate) + 1}, {"bytes", fs::file_size(path)}};
}

// ---------------------------------------------------------------- presets and settings

Preset::Type type_param(const json& params)
{
    const std::string type = params.at("type").get<std::string>();
    if (type == "printer")
        return Preset::TYPE_PRINTER;
    if (type == "filament")
        return Preset::TYPE_FILAMENT;
    if (type == "process")
        return Preset::TYPE_PRINT;
    bad_params("the preset type is printer, filament or process");
}

json cmd_presets(const json& params)
{
    const PresetCollection& collection = *wxGetApp().get_tab(type_param(params))->get_presets();
    json                    list       = json::array();
    for (const Preset& preset : collection.get_presets())
        if (preset.is_visible && !preset.is_default && preset.is_compatible)
            list.push_back({{"name", preset.name}, {"kind", preset.is_project_embedded ? "project" : preset.is_system ? "system" : "user"}});
    return {{"presets", list}, {"selected", collection.get_selected_preset().name}, {"filaments", filament_slots()}};
}

// An exact name, or text that matches exactly one selectable preset.
std::string find_preset_name(const PresetCollection& collection, const std::string& wanted)
{
    std::vector<std::string> matches;
    for (const Preset& preset : collection.get_presets()) {
        if (!preset.is_visible || preset.is_default || !preset.is_compatible)
            continue;
        if (preset.name == wanted)
            return preset.name;
        if (boost::icontains(preset.name, wanted))
            matches.push_back(preset.name);
    }
    if (matches.size() == 1)
        return matches.front();
    if (matches.empty())
        bad_params("no compatible preset matches '" + wanted + "'");
    bad_params("'" + wanted + "' matches several presets:\n  " + boost::join(matches, "\n  "));
}

void after_preset_change()
{
    plater().update_project_dirty_from_presets();
    presets().export_selections(*wxGetApp().app_config);
    plater().on_config_change(presets().full_config());
    for (int i = 0; i < plates().get_plate_count(); ++i)
        plates().get_plate(i)->update_slice_result_valid_state(false);
}

json cmd_set_preset(const json& params)
{
    require_idle_ui();
    refuse_if_slicing();
    const Preset::Type type  = type_param(params);
    Tab&               tab   = *wxGetApp().get_tab(type);
    const std::string  name  = find_preset_name(*tab.get_presets(), params.at("name").get<std::string>());
    const bool         force = params.value("force", false);

    if (type == Preset::TYPE_FILAMENT) {
        auto&     slots = presets().filament_presets;
        const int slot  = params.value("slot", 1) - 1;
        if (slot < 0 || slot >= int(slots.size()))
            bad_params("no such filament slot; there are " + std::to_string(slots.size()));
        if (slots[slot] == name)
            return cmd_state({});
        if (tab.current_preset_is_dirty()) {
            if (!force)
                refuse("the filament preset has unsaved changes (use --force to discard them)");
            tab.get_presets()->discard_current_changes();
        }
        const std::string old = slots[slot];
        presets().set_filament_preset(slot, name);
        if (!plater().on_filament_change(slot)) {
            presets().set_filament_preset(slot, old);
            refuse("Bambu Studio did not accept the filament");
        }
        if (slots.size() == 1)
            tab.select_preset(name);
        plater().sidebar().update_presets(Preset::TYPE_FILAMENT);
    } else {
        if (tab.current_preset_is_dirty()) {
            if (!force)
                refuse("the " + params["type"].get<std::string>() + " preset has unsaved changes (use --force to discard them)");
            tab.get_presets()->discard_current_changes();
        }
        // Switching printers moves the plates; this keeps the objects on them, as the sidebar does.
        bool selected = false;
        plater().update_objects_position_when_select_preset([&] { selected = tab.select_preset(name); });
        if (!selected)
            refuse("Bambu Studio did not switch the preset");
    }
    after_preset_change();
    return cmd_state({});
}

json describe_option(const std::string& key, const DynamicPrintConfig& config, const std::string& where)
{
    const ConfigOptionDef* def = config.def()->get(key);
    json out{{"key", key}, {"value", config.opt_serialize(key)}, {"where", where}};
    if (def) {
        out["label"] = def->label;
        if (!def->sidetext.empty())
            out["unit"] = def->sidetext;
        if (!def->enum_values.empty())
            out["choices"] = def->enum_values;
    }
    return out;
}

json cmd_settings(const json& params)
{
    static const std::vector<std::string> common{
        "layer_height", "initial_layer_print_height", "wall_loops", "top_shell_layers", "bottom_shell_layers",
        "sparse_infill_density", "sparse_infill_pattern", "enable_support", "support_type", "support_threshold_angle",
        "brim_type", "brim_width", "seam_position", "ironing_type", "enable_prime_tower", "print_sequence", "curr_bed_type"};
    const std::vector<std::pair<std::string, const DynamicPrintConfig*>> sources{
        {"process", &presets().prints.get_edited_preset().config},
        {"project", &presets().project_config},
        {"filament", &presets().filaments.get_edited_preset().config},
        {"printer", &presets().printers.get_edited_preset().config}};
    const bool all_common = !params.contains("keys") || params["keys"].empty();
    json       out        = json::array();
    for (const std::string& key : all_common ? common : params["keys"].get<std::vector<std::string>>()) {
        const auto found = std::find_if(sources.begin(), sources.end(), [&key](const auto& s) { return s.second->has(key); });
        if (found != sources.end())
            out.push_back(describe_option(key, *found->second, found->first));
        else if (!all_common)
            bad_params("unknown setting '" + key + "'");
    }
    return {{"settings", out}};
}

json cmd_set(const json& params)
{
    require_idle_ui();
    refuse_if_slicing();
    Tab&               tab    = *wxGetApp().get_tab(Preset::TYPE_PRINT);
    DynamicPrintConfig config = *tab.get_config();
    json               before = json::object();
    for (const auto& [key, value] : params.at("values").items()) {
        const ConfigOption* option = config.option(key);
        if (!option)
            bad_params("'" + key + "' is not a process setting");
        std::string text = value.get<std::string>();
        // Multi-extruder printers store one value per nozzle variant; a single value applies to all.
        if (option->is_vector() && text.find(',') == std::string::npos) {
            const size_t count = static_cast<const ConfigOptionVectorBase*>(option)->size();
            text               = boost::join(std::vector<std::string>(std::max<size_t>(count, 1), text), ",");
        }
        before[key] = option->serialize();
        try {
            config.set_deserialize_strict(key, text);
        } catch (const std::exception&) {
            const ConfigOptionDef* def = config.def()->get(key);
            bad_params("'" + value.get<std::string>() + "' is not valid for " + key +
                       (def && !def->enum_values.empty() ? " (one of: " + boost::join(def->enum_values, ", ") + ")" : ""));
        }
        const ConfigOptionDef* def    = config.def()->get(key);
        const auto             ranged = [&](double v) {
            if (def && (v < def->min || v > def->max))
                bad_params(key + " must be between " + std::to_string(def->min) + " and " + std::to_string(def->max));
        };
        if (const auto f = dynamic_cast<const ConfigOptionFloat*>(config.option(key)))
            ranged(f->value);
        else if (const auto i = dynamic_cast<const ConfigOptionInt*>(config.option(key)))
            ranged(i->value);
        else if (const auto p = dynamic_cast<const ConfigOptionPercent*>(config.option(key)))
            ranged(p->value);
    }
    tab.load_config(config);
    after_preset_change();
    json changed = json::array();
    for (const auto& [key, old] : before.items()) // read back: the tab may adjust dependent settings
        changed.push_back({{"key", key}, {"old", old}, {"value", tab.get_config()->opt_serialize(key)}});
    return {{"changed", changed}};
}

// ---------------------------------------------------------------- slicing

json slice_result(PartPlate& plate)
{
    GCodeProcessorResult* result = plate.get_slice_result();
    // While a .gcode.3mf is still being read in, its result is valid but incomplete.
    const bool filling = plater().is_background_process_slicing() && &plate == plates().get_curr_plate();
    if (!plate.is_slice_result_valid() || !result || filling)
        return nullptr;
    const auto& stats     = result->print_statistics;
    const auto& mode      = stats.modes[size_t(PrintEstimatedStatistics::ETimeMode::Normal)];
    json        filaments = json::array();
    double      grams = 0, meters = 0;
    for (const auto& [index, volume] : stats.total_volumes_per_extruder) {
        if (index >= result->filament_diameters.size() || index >= result->filament_densities.size())
            continue;
        const double area = PI * sqr(0.5 * result->filament_diameters[index]);
        const double m    = area > 0 ? volume / area / 1000. : 0.;
        const double g    = volume * result->filament_densities[index] / 1000.;
        grams += g;
        meters += m;
        filaments.push_back({{"slot", index + 1},
                             {"preset", index < presets().filament_presets.size() ? presets().filament_presets[index] : ""},
                             {"grams", round_to(g, .01)},
                             {"meters", round_to(m, .01)}});
    }
    json warnings = json::array();
    for (GCodeProcessorResult::SliceWarning warning : result->warnings) {
        const std::string text = boost::trim_copy(u8(Plater::get_slice_warning_string(warning)));
        warnings.push_back(text.empty() ? warning.msg : text);
    }
    if (result->toolpath_outside)
        warnings.push_back("a toolpath goes outside the plate");
    if (result->conflict_result)
        warnings.push_back("toolpaths of different objects collide");
    return {{"seconds", std::lround(mode.time)},
            {"prepare_seconds", std::lround(mode.prepare_time)},
            {"layers", mode.layers_times.size()},
            {"grams", round_to(grams, .01)},
            {"meters", round_to(meters, .01)},
            {"filaments", filaments},
            {"ready_to_print", plate.is_slice_result_ready_for_print()},
            {"warnings", warnings}};
}

json cmd_slice_status(const json& params)
{
    PartPlate& plate = plate_param(params);
    return {{"plate", index_of(plate) + 1},
            {"slicing", plater().is_background_process_slicing()},
            {"percent", std::lround(std::max(0.f, plate.get_slicing_percent()))},
            {"result", slice_result(plate)},
            {"errors", warnings_shown(true)},
            {"warnings", warnings_shown(false)}};
}

json cmd_slice(const json& params)
{
    require_idle_ui();
    refuse_if_slicing();
    if (plater().only_gcode_mode() || plater().using_exported_file())
        refuse("the open file is already sliced and has no model");
    PartPlate& plate = plate_param(params);
    if (index_of(plate) != plates().get_curr_plate_index())
        plater().select_plate(index_of(plate));
    plater().exit_gizmo();
    plater().update(true, true);
    if (plate.is_slice_result_valid())
        return cmd_slice_status(params);
    if (!plate.has_printable_instances())
        refuse("plate " + std::to_string(index_of(plate) + 1) + " has nothing to print on it");
    if (plater().sidebar().has_incompatible_filament())
        refuse("a filament on the plate is not compatible with the printer");
    if (plater().sidebar().has_broken_mixed_filament())
        refuse("a mixed filament on the plate is incomplete");
    if (!plate.can_slice()) {
        const auto errors = warnings_shown(true);
        refuse("the plate cannot be sliced" + (errors.empty() ? std::string() : ": " + boost::join(errors, "; ")));
    }
    if (!wxGetApp().check_slice_version_policy())
        refuse("this Bambu Studio version is not allowed to slice");
    SimpleEvent event(EVT_GLTOOLBAR_SLICE_PLATE);
    event.SetEventObject(&plater());
    plater().GetEventHandler()->ProcessEvent(event);
    return cmd_slice_status(params);
}

// ---------------------------------------------------------------- screenshots

json cmd_shot(const json& params)
{
    static const std::set<std::string> views{"iso", "iso_1", "iso_2", "iso_3", "left", "right", "top", "bottom", "front", "rear", "topfront"};
    const std::string path   = params.at("path").get<std::string>();
    const std::string view   = params.value("view", "");
    const int         width  = params.value("width", 1600);
    const int         height = params.value("height", 1000);
    if (!view.empty() && !views.count(view))
        bad_params("the view is one of: " + boost::join(views, ", "));
    if (width < 64 || height < 64 || width > 4096 || height > 4096)
        bad_params("the size must be between 64 and 4096");
    if (!fs::path(path).is_absolute() || !fs::is_directory(fs::path(path).parent_path()))
        bad_params("no such folder: " + fs::path(path).parent_path().string());

    PartPlate&    plate = *plates().get_curr_plate();
    BoundingBoxf3 box;
    if (!params.value("whole_plate", false))
        for (ModelObject* object : plate.get_objects_on_this_plate())
            for (size_t i = 0; i < object->instances.size(); ++i)
                if (plate.contain_instance_totally(object, int(i)))
                    box.merge(object->instance_bounding_box(i));
    if (!box.defined)
        box = plate.get_bounding_box(true);

    const bool  preview = plater().is_preview_shown();
    GLCanvas3D* canvas  = preview ? plater().get_preview_canvas3D() : plater().get_view3D_canvas3D();
    std::vector<unsigned char> pixels;
    if (!canvas || !canvas->capture_scene(width, height, view, box, pixels))
        refuse("the 3D view cannot be rendered yet (it has never been shown, or offscreen rendering is unavailable)");

    wxImage        image(width, height, false);
    unsigned char* out = image.GetData();
    for (int y = height - 1; y >= 0; --y)
        for (int x = 0; x < width; ++x) {
            const unsigned char* pixel = &pixels[(size_t(y) * width + x) * 4];
            out                        = std::copy(pixel, pixel + 3, out);
        }
    if (!image.SaveFile(from_u8(path), wxBITMAP_TYPE_PNG))
        refuse("cannot write " + path);
    return {{"path", path}, {"width", width}, {"height", height}, {"showing", preview ? "preview" : "prepare"}};
}

// ---------------------------------------------------------------- printers

DeviceManager& devices()
{
    DeviceManager* manager = wxGetApp().getDeviceManager();
    if (!manager)
        refuse("the network plug-in is not loaded");
    return *manager;
}

MachineObject& printer_param(const json& params)
{
    if (!params.contains("printer") || params["printer"].is_null()) {
        if (!devices().get_selected_machine())
            devices().load_last_machine(); // what the Device tab does when it is first shown
        if (MachineObject* machine = devices().get_selected_machine())
            return *machine;
        refuse("no printer is selected (see 'printers')");
    }
    const std::string           wanted = params["printer"].get<std::string>();
    std::vector<MachineObject*> matches;
    for (const auto& [id, machine] : devices().get_my_machine_list())
        if (machine && (id == wanted || boost::iequals(machine->get_dev_name(), wanted)))
            matches.push_back(machine);
    if (matches.empty())
        bad_params("none of your printers is called '" + wanted + "' (see 'printers')");
    if (matches.size() > 1)
        bad_params("several printers are called '" + wanted + "'; use the id shown by 'printers'");
    return *matches.front();
}

// Only the selected printer streams its status to Bambu Studio.
MachineObject& live_printer_param(const json& params)
{
    MachineObject& machine = printer_param(params);
    if (devices().get_selected_machine() != &machine)
        refuse("Bambu Studio is not following '" + machine.get_dev_name() + "' (run 'select-printer' first)");
    if (!machine.is_info_ready(false))
        refuse("'" + machine.get_dev_name() + "' has not reported its status yet" + (machine.is_online() ? "; try again in a few seconds" : " and is offline"));
    return machine;
}

json cmd_printers(const json&)
{
    const MachineObject* selected = devices().get_selected_machine();
    const auto           mine     = devices().get_my_machine_list();
    json                 list     = json::array();
    const auto           add      = [&](const std::string& id, MachineObject& machine, bool bound) {
        list.push_back({{"name", machine.get_dev_name()},
                        {"id", id},
                        {"model", u8(machine.get_printer_type_display_str())},
                        {"ip", machine.get_dev_ip()},
                        {"connection", machine.connection_type()},
                        {"online", machine.is_online()},
                        {"selected", &machine == selected},
                        {"yours", bound}});
    };
    for (const auto& [id, machine] : mine)
        if (machine)
            add(id, *machine, true);
    for (const auto& [id, machine] : devices().get_local_machinelist())
        if (machine && !mine.count(id))
            add(id, *machine, false);
    return {{"printers", list}, {"logged_in", wxGetApp().getAgent() && wxGetApp().getAgent()->is_user_login()}};
}

json cmd_select_printer(const json& params)
{
    require_idle_ui();
    MachineObject& machine = printer_param(params);
    if (machine.is_lan_mode_printer() && !machine.has_access_right())
        refuse("the printer needs its access code entered in Bambu Studio first");
    if (!devices().set_selected_machine(machine.get_dev_id()))
        refuse("Bambu Studio did not switch to the printer");
    return {{"name", machine.get_dev_name()}, {"id", machine.get_dev_id()}};
}

std::string slot_label(MachineObject& machine, int tray_id)
{
    return u8(wxGetApp().transition_tridid(tray_id, machine.GetExtderSystem()->GetTotalExtderCount(), &machine));
}

// Tray numbers as used in a print job, with the tray and the extruders it can feed.
struct Tray
{
    int           id;
    int           ams_id;
    int           slot_id;
    DevAmsTray    tray;
    std::set<int> extruders;
    std::string   label;
};

std::vector<Tray> all_trays(MachineObject& machine)
{
    std::vector<Tray> out;
    for (const auto& [id, where] : machine.GetFilaSystem()->GetTrayIndexMap()) {
        const auto tray = machine.get_tray(where.first, where.second);
        if (!tray)
            continue;
        std::set<int> extruders;
        if (id == VIRTUAL_TRAY_MAIN_ID)
            extruders = {MAIN_EXTRUDER_ID};
        else if (id == VIRTUAL_TRAY_DEPUTY_ID)
            extruders = {DEPUTY_EXTRUDER_ID};
        else if (const DevAms* ams = machine.GetFilaSystem()->GetAmsById(std::to_string(where.first)))
            extruders = ams->GetBindedExtruderSet();
        out.push_back({id, where.first, where.second, *tray, extruders, slot_label(machine, id)});
    }
    return out;
}

json extruder_names(const MachineObject& machine, const std::set<int>& extruders)
{
    json out = json::array();
    if (machine.GetExtderSystem()->GetTotalExtderCount() > 1)
        for (const int id : extruders)
            out.push_back(id == MAIN_EXTRUDER_ID ? "right" : "left");
    return out;
}

// "Bambu PLA Silk"; the tray itself only reports a filament id and a broad material
std::string filament_name(const DevAmsTray& tray)
{
    const auto known = presets().get_filament_by_filament_id(tray.get_filament_id());
    return known ? known->filament_name : tray.sub_brands;
}

json cmd_ams(const json& params)
{
    MachineObject& machine = live_printer_param(params);
    json           units   = json::array();
    for (const auto& [id, ams] : machine.GetFilaSystem()->GetAmsList())
        if (ams && ams->IsExist()) {
            json unit{{"unit", u8(ams->GetDisplayName())}, {"extruders", extruder_names(machine, ams->GetBindedExtruderSet())}, {"temperature", ams->GetCurrentTemperature()}};
            if (ams->SupportHumidityPercent())
                unit["humidity_percent"] = ams->GetHumidityPercent();
            else if (ams->SupportHumidityLevel())
                unit["humidity_level"] = ams->GetHumidityLevel();
            if (ams->SupportDrying() && ams->GetLeftDryTime() > 0)
                unit["drying_minutes_left"] = ams->GetLeftDryTime();
            units.push_back(unit);
        }
    json trays = json::array();
    for (Tray& t : all_trays(machine)) {
        json tray{{"slot", t.label}, {"extruders", extruder_names(machine, t.extruders)}, {"loaded", t.tray.is_exists || t.id >= VIRTUAL_TRAY_DEPUTY_ID}};
        if (t.tray.is_tray_info_ready()) {
            tray["material"] = t.tray.get_display_filament_type();
            tray["name"]     = filament_name(t.tray);
            tray["color"]    = "#" + t.tray.color;
            if (t.tray.remain >= 0 && t.id < VIRTUAL_TRAY_DEPUTY_ID)
                tray["remaining_percent"] = t.tray.remain;
            if (const auto grams = t.tray.get_filament_remain_weight())
                tray["remaining_grams"] = *grams;
        }
        trays.push_back(tray);
    }
    return {{"printer", machine.get_dev_name()}, {"units", units}, {"trays", trays}};
}

json cmd_status(const json& params)
{
    MachineObject& machine   = live_printer_param(params);
    const bool     dual      = machine.GetExtderSystem()->GetTotalExtderCount() > 1;
    json           extruders = json::array();
    for (const DevExtder& extruder : machine.GetExtderSystem()->GetExtruders())
        extruders.push_back({{"name", !dual ? "nozzle" : extruder.GetExtId() == MAIN_EXTRUDER_ID ? "right nozzle" : "left nozzle"},
                             {"diameter", round_to(extruder.GetNozzleDiameter(), .01)},
                             {"temperature", extruder.GetCurrentTemp()},
                             {"target", extruder.GetTargetTemp()}});
    json        problems = json::array();
    HMSQueryMgr* messages = wxGetApp().get_hms_query_mgr();
    if (machine.print_error != 0) // codes without a text are internal; the Device tab hides those too
        problems.push_back({{"code", machine.get_print_error_str()}, {"text", u8(messages->query_error(machine.get_dev_id(), machine.print_error).text)}});
    for (const DevHMSItem& item : machine.GetHMS()->GetHMSItems()) {
        const HMSResult message = messages->query_hms(machine.get_dev_id(), item.get_long_error_code());
        if (message.status != HMSStatus::Ready || !message.text.empty())
            problems.push_back({{"code", item.get_long_error_code()}, {"text", u8(message.text)}});
    }
    json out{{"printer", machine.get_dev_name()},
             {"online", machine.is_online()},
             {"state", machine.print_status},
             {"printing", machine.is_in_printing()},
             {"extruders", extruders},
             {"bed", {{"temperature", machine.GetBed()->GetBedTemp()}, {"target", machine.GetBed()->GetBedTempTarget()}}},
             {"problems", problems}};
    if (machine.GetChamber()->HasChamber())
        out["chamber"] = {{"temperature", machine.GetChamber()->GetChamberTemp()}, {"target", machine.GetChamber()->GetChamberTempTarget()}};
    if (!machine.subtask_name.empty())
        out["job"] = {{"name", machine.subtask_name},
                      {"stage", u8(machine.get_curr_stage())},
                      {"percent", machine.mc_print_percent},
                      {"seconds_left", machine.mc_left_time},
                      {"layer", machine.curr_layer},
                      {"layers", machine.total_layers}};
    return out;
}

} // namespace

// ---------------------------------------------------------------- printing

// Drives Bambu Studio's own "Send print job" dialog, so the checks and the filament mapping are the
// ones the user would get. A dry run keeps the dialog hidden. Sending needs the real, visible one:
// the user sees what is about to happen, and the send job closes it when it is done.
struct RemotePrint
{
    static inline wxWeakRef<SelectMachineDialog> s_hidden;
    static inline std::string                    s_printer;          // id the client asked for
    static inline std::string                    s_previous_printer; // to undo the selection after a dry run
    static inline bool                           s_visible{false};   // this session opened the visible dialog
    static inline bool                           s_sent{false};      // the send job reported success

    static SelectMachineDialog* visible_dialog()
    {
        auto dialog = dynamic_cast<SelectMachineDialog*>(plater().get_select_machine_dialog());
        return dialog && dialog->IsModal() ? dialog : nullptr;
    }

    static SelectMachineDialog* dialog() { return s_visible ? visible_dialog() : s_hidden.get(); }

    static void drop_hidden()
    {
        if (!s_hidden)
            return;
        s_hidden->m_refresh_timer->Stop();
        s_hidden->Destroy();
        s_hidden = nullptr;
        if (DeviceManager* manager = wxGetApp().getDeviceManager(); manager && !s_previous_printer.empty() && s_previous_printer != s_printer) {
            // The user may have switched printers while the hidden dialog was checking.
            auto* current = manager->get_selected_machine();
            if (current && current->get_dev_id() == s_printer)
                manager->set_selected_machine(s_previous_printer);
        }
    }

    static json open(const json& params)
    {
        require_idle_ui();
        refuse_if_slicing();
        drop_hidden();
        if (plater().only_gcode_mode())
            refuse("a plain .gcode file cannot be sent; use a .gcode.3mf");
        PartPlate& plate = plate_param(params);
        if (index_of(plate) != plates().get_curr_plate_index())
            plater().select_plate(index_of(plate));
        if (!plate.is_slice_result_ready_for_print())
            refuse("plate " + std::to_string(index_of(plate) + 1) + " is not sliced or cannot be printed (run 'slice' first)");
        MachineObject& machine = printer_param(params);
        if (machine.is_lan_mode_printer() && !machine.has_access_right())
            refuse("the printer needs its access code entered in Bambu Studio first");

        MachineObject* previous = devices().get_selected_machine();
        s_previous_printer      = previous ? previous->get_dev_id() : "";
        s_printer               = machine.get_dev_id();
        if (previous != &machine)
            devices().set_selected_machine(s_printer);

        s_sent    = false;
        s_visible = params.value("visible", false);
        if (s_visible) {
            wxPostEvent(&plater(), SimpleEvent(EVT_GLTOOLBAR_PRINT_PLATE));
        } else {
            auto hidden = new SelectMachineDialog(&plater());
            s_hidden    = hidden;
            hidden->set_print_type(PrintFromType::FROM_NORMAL);
            hidden->prepare(index_of(plate));
            // SelectMachineDialog::Show(true), without showing it
            hidden->m_printer_last_select = s_printer;
            hidden->EnableEditing(true);
            hidden->m_refresh_timer->Start(1000);
            hidden->show_status(PrintDialogStatus::PrintStatusInit);
            hidden->set_default();
            hidden->update_user_machine_list();
            hidden->update_by_obj(hidden->get_current_machine());
        }
        return {{"printer", machine.get_dev_name()}, {"printer_id", s_printer}, {"plate", index_of(plate) + 1}};
    }

    static void ensure_printer(SelectMachineDialog& d)
    {
        if (d.m_list.empty() || d.m_printer_last_select == s_printer || d.m_is_in_sending_mode)
            return;
        for (size_t i = 0; i < d.m_list.size(); ++i)
            if (d.m_list[i]->get_dev_id() == s_printer) {
                ComboBox* combo = d.m_printer_box->GetPrinterComboBox();
                combo->SetSelection(int(i));
                wxCommandEvent event(wxEVT_COMBOBOX);
                event.SetEventObject(combo);
                combo->GetEventHandler()->ProcessEvent(event);
                return;
            }
    }

    // project filament slot -> AMS slot label, for the filaments this plate uses
    static json mapping(SelectMachineDialog& d)
    {
        json           out     = json::array();
        MachineObject* machine = d.get_current_machine();
        const json     slice   = slice_result(*plates().get_curr_plate());
        for (const FilamentInfo& need : d.m_filaments) {
            double grams = need.used_g;
            if (slice.is_object())
                for (const auto& used : slice["filaments"])
                    if (used["slot"] == need.id + 1)
                        grams = used["grams"].get<double>();
            json entry{{"slot", need.id + 1}, {"material", need.type}, {"color", need.color}, {"grams", round_to(grams, .01)}, {"to", nullptr}};
            if (d.m_filaments_map.size() > size_t(need.id) && machine && machine->GetExtderSystem()->GetTotalExtderCount() > 1)
                entry["extruder"] = d.m_filaments_map[need.id] == 1 ? "left" : "right";
            for (const FilamentInfo& mapped : d.m_ams_mapping_result)
                if (mapped.id == need.id && mapped.tray_id >= 0 && machine) {
                    entry["to"]          = slot_label(*machine, mapped.tray_id);
                    entry["to_material"] = mapped.type;
                    entry["to_color"]    = "#" + boost::trim_left_copy_if(mapped.color, boost::is_any_of("#"));
                    if (const auto tray = machine->get_tray(mapped.ams_id, mapped.slot_id))
                        entry["to_name"] = filament_name(*tray);
                }
            out.push_back(entry);
        }
        return out;
    }

    static json messages(const SelectMachineDialog& d)
    {
        json out = json::array();
        for (const auto* list : {&d.m_pre_print_checker.printerList, &d.m_pre_print_checker.filamentList})
            for (const prePrintInfo& info : *list) {
                std::string text = boost::trim_copy(u8(info.msg));
                if (!info.tips.empty())
                    text += " " + boost::trim_copy(u8(info.tips));
                out.push_back({{"level", info.level == prePrintInfoLevel::Error ? "error" : info.level == prePrintInfoLevel::Warning ? "warning" : "info"}, {"text", text}});
            }
        return out;
    }

    static bool ready(SelectMachineDialog& d)
    {
        return d.m_button_ensure->IsEnabled() && d.m_print_page_mode == PrintPageModePrepare && !d.m_is_in_sending_mode &&
               !PrePrintChecker::is_error(d.m_print_status) && d.m_printer_last_select == s_printer && !d.m_ams_mapping_result.empty();
    }

    static json status(const json&)
    {
        SelectMachineDialog* d     = dialog();
        wxDialog*            modal = find_modal_dialog();
        const bool other_dialog    = modal && modal != d;
        json out{{"open", d != nullptr}, {"visible", s_visible}, {"sent", s_sent}, {"question", other_dialog ? describe_dialog(modal) : json(nullptr)}};
        if (!d)
            return out;
        ensure_printer(*d);
        MachineObject* machine = d->get_current_machine();
        json           options = json::object();
        for (const auto& [name, option] : d->m_checkbox_list)
            if (option && option->IsShown())
                options[name] = option->getValue();
        out.update({{"printer", machine ? machine->get_dev_name() : ""},
                    {"printer_id", d->m_printer_last_select},
                    {"status", PrePrintChecker::get_print_status_info(d->m_print_status)},
                    {"can_send", ready(*d)},
                    {"sending", d->m_is_in_sending_mode},
                    {"send_message", u8(d->m_status_bar->get_status_text())},
                    {"send_error", d->m_print_error_code != 0 || !d->m_print_error_msg.empty() ? std::to_string(d->m_print_error_code) + " " + d->m_print_error_msg : ""},
                    {"mapping", mapping(*d)},
                    {"messages", messages(*d)},
                    {"options", options}});
        return out;
    }

    static SelectMachineDialog& require_dialog()
    {
        SelectMachineDialog* d = dialog();
        if (!d)
            refuse("no print is being prepared");
        if (d->m_is_in_sending_mode)
            refuse("the print job is already being sent");
        return *d;
    }

    // Same rules as the mapping popup: right material, slot filled, reachable by the extruder.
    static json map(const json& params)
    {
        SelectMachineDialog& d       = require_dialog();
        MachineObject*       machine = d.get_current_machine();
        if (!machine)
            refuse("the printer is not ready");
        auto trays = all_trays(*machine);
        for (const auto& [slot_text, label] : params.at("map").items()) {
            const int  id   = std::atoi(slot_text.c_str()) - 1;
            const auto need = std::find_if(d.m_filaments.begin(), d.m_filaments.end(), [id](const FilamentInfo& f) { return f.id == id; });
            if (need == d.m_filaments.end())
                bad_params("the plate does not use filament " + slot_text);
            const std::string wanted = label.get<std::string>();
            const auto tray = std::find_if(trays.begin(), trays.end(), [&wanted](const Tray& t) { return boost::iequals(t.label, wanted); });
            if (tray == trays.end())
                bad_params("the printer has no slot " + wanted);
            if (!tray->tray.is_tray_info_ready())
                refuse("slot " + tray->label + " is empty or its filament is not set");
            if (tray->tray.get_filament_type() != need->type)
                refuse("slot " + tray->label + " holds " + tray->tray.get_filament_type() + ", but filament " + slot_text + " is " + need->type);
            if (machine->GetExtderSystem()->GetTotalExtderCount() > 1 && size_t(id) < d.m_filaments_map.size() && !machine->GetFilaSwitch()->IsInstalled()) {
                const int extruder = d.m_filaments_map[id] == 1 ? DEPUTY_EXTRUDER_ID : MAIN_EXTRUDER_ID;
                if (!tray->extruders.count(extruder))
                    refuse("slot " + tray->label + " does not feed the nozzle filament " + slot_text + " was sliced for");
            }
            const wxColour color = tray->tray.get_color();
            wxCommandEvent event(EVT_SET_FINISH_MAPPING);
            event.SetInt(tray->id);
            event.SetString(wxString::Format("%d|%d|%d|%d|%s|%d|%d|%d", color.Red(), color.Green(), color.Blue(), color.Alpha(),
                                             from_u8(tray->label), id, tray->ams_id, tray->slot_id));
            const int current       = d.m_current_filament_id;
            d.m_current_filament_id = id;
            d.on_set_finish_mapping(event);
            d.m_current_filament_id = current;
        }
        d.update_show_status(machine);
        return status({});
    }

    // Starts a real print. The client repeats the printer and the mapping it showed, so nothing that
    // changed in between can slip through.
    static json send(const json& params)
    {
        if (!params.value("confirm", false))
            refuse("sending needs confirm: true");
        SelectMachineDialog& d = require_dialog();
        if (!s_visible || find_modal_dialog() != &d)
            refuse("sending needs the visible print dialog, with nothing else open");
        d.update_show_status(d.get_current_machine());
        if (!ready(d))
            throw CommandError(Refused, "Bambu Studio does not allow sending now", messages(d));
        if (params.at("printer_id").get<std::string>() != d.m_printer_last_select)
            refuse("the selected printer changed");
        std::map<std::string, std::string> shown, now;
        for (const auto& entry : mapping(d)) {
            if (!entry["to"].is_string())
                refuse("filament " + entry["slot"].dump() + " has no AMS slot");
            now[entry["slot"].dump()] = entry["to"].get<std::string>();
        }
        params.at("mapping").get_to(shown);
        if (shown != now)
            throw CommandError(Refused, "the filament mapping changed", mapping(d));
        if (!params.value("accept_warnings", false))
            for (const auto& message : messages(d))
                if (message["level"] == "warning")
                    throw CommandError(Refused, "there are warnings (use --accept-warnings to print anyway)", messages(d));
        // Fired only when the job succeeded; Bambu Studio's own handler then closes the dialog.
        static wxWeakRef<Plater> watched;
        if (watched.get() != &plater()) {
            watched = &plater();
            plater().Bind(wxEventTypeTag<wxCommandEvent>(plater().get_print_finished_event()), [](wxCommandEvent& e) {
                s_sent = true;
                e.Skip();
            });
        }
        s_sent = false;
        wxCommandEvent click(wxEVT_BUTTON, d.m_button_ensure->GetId());
        click.SetEventObject(d.m_button_ensure);
        wxPostEvent(d.m_button_ensure, click);
        return {{"sent", true}};
    }

    // The "Pre-print check" question that can follow send().
    static json answer(const json& params)
    {
        const bool accept  = params.at("accept").get<bool>();
        auto       confirm = dynamic_cast<ConfirmBeforeSendDialog*>(find_modal_dialog());
        if (!s_visible || !confirm || confirm->GetParent() != visible_dialog())
            refuse("there is no pre-print question to answer");
        if (accept) {
            wxCommandEvent event(EVT_SECONDARY_CHECK_CONFIRM, confirm->GetId());
            event.SetEventObject(confirm);
            confirm->GetEventHandler()->ProcessEvent(event);
        }
        confirm->on_hide();
        return {{"accepted", accept}};
    }

    static json close(const json&)
    {
        if (s_visible) {
            if (SelectMachineDialog* d = visible_dialog()) {
                if (d->m_is_in_sending_mode)
                    refuse("the print job is already being sent; cancel it in the window");
                if (find_modal_dialog() != d)
                    refuse("another dialog is open on top of the print dialog");
                d->EndModal(wxID_CANCEL);
            }
            s_visible = false;
        } else
            drop_hidden();
        return {{"closed", true}};
    }
};

// ---------------------------------------------------------------- dispatch

namespace RemoteControl {

json top_modal_dialog()
{
    wxDialog* dialog = find_modal_dialog();
    return dialog ? describe_dialog(dialog) : json(nullptr);
}

bool runs_while_busy(const std::string& method) { return method == "ping" || method == "dialog" || method == "dialog.answer"; }

void client_disconnected() { RemotePrint::drop_hidden(); }

void shutdown_commands() { RemotePrint::drop_hidden(); }

json run_command(const std::string& method, const json& params)
{
    static const std::map<std::string, std::function<json(const json&)>> commands{
        {"ping", cmd_ping},
        {"state", cmd_state},
        {"open", cmd_open},
        {"reload", cmd_reload},
        {"save", cmd_save},
        {"export-gcode", cmd_export_gcode},
        {"presets", cmd_presets},
        {"set-preset", cmd_set_preset},
        {"settings", cmd_settings},
        {"set", cmd_set},
        {"slice", cmd_slice},
        {"slice.status", cmd_slice_status},
        {"shot", cmd_shot},
        {"printers", cmd_printers},
        {"select-printer", cmd_select_printer},
        {"ams", cmd_ams},
        {"status", cmd_status},
        {"dialog", cmd_dialog},
        {"dialog.answer", cmd_dialog_answer},
        {"print.open", RemotePrint::open},
        {"print.status", RemotePrint::status},
        {"print.map", RemotePrint::map},
        {"print.send", RemotePrint::send},
        {"print.answer", RemotePrint::answer},
        {"print.close", RemotePrint::close},
    };
    const auto command = commands.find(method);
    if (command == commands.end())
        throw CommandError(MethodNotFound, "unknown method '" + method + "'");
    return command->second(params);
}

} // namespace RemoteControl
}} // namespace Slic3r::GUI
