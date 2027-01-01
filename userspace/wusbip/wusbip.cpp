/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "wusbip.h"
#include "elevated_persistent.h"
#include "taskbaricon.h"
#include "resource.h"
#include "persist.h"
#include "wxutils.h"
#include "utils.h"
#include "font.h"
#include "log.h"
#include "app.h"

#include <libusbip/persistent.h>
#include <libusbip/src/file_ver.h>
#include <libusbip/src/usb_ids.h>

#include <wx/event.h>
#include <wx/msgdlg.h>
#include <wx/aboutdlg.h>
#include <wx/busyinfo.h>
#include <wx/dataview.h>
#include <wx/config.h>
#include <wx/textdlg.h>
#include <wx/headerctrl.h>
#include <wx/clipbrd.h>
#include <wx/persist/dataview.h>
#include <wx/wupdlock.h>
#include <wx/iconbndl.h>
#include <wx/bmpbndl.h>

#include <shellapi.h>

#include <algorithm>
#include <format>
#include <set>

namespace
{

using namespace usbip;

auto &g_key_devices = L"/devices";
auto &g_key_url = L"url";

/*
 * Menu/View/Appearance, radio items
 */
inline auto get_appearance_itemid(_In_ int appearance) noexcept
{
        return wxID_FILE1 + appearance;
}

inline auto get_appearance_value(_In_ int itemid) noexcept
{
        wxASSERT(itemid >= wxID_FILE1);
        return itemid - wxID_FILE1;
}

/*
 * COL_PERSISTENT is not saved with these GUI flags.
 */
consteval auto get_saved_keys()
{
        using key_val = std::pair<const wchar_t* const, column_pos_t>;

        return std::to_array<key_val>({
                { L"busid", COL_BUSID },
                { L"devid", COL_DEVID },
                { L"speed", COL_SPEED },
                { L"vendor", COL_VENDOR },
                { L"product", COL_PRODUCT },
                { L"serial", COL_SERIAL },
                { L"receive_mode", COL_RECEIVE_MODE },
                { L"isolation", COL_ISOLATION },
                { L"reconnect", COL_RECONNECT },
                { L"notes", COL_NOTES },
        });
}

consteval auto get_saved_flags()
{
        unsigned int flags{};

        for (auto [key, col]: get_saved_keys()) {
                flags |= mkflag(col);
        }

        return flags;
}

constexpr auto is_port_residual(_In_ state st)
{
        switch (st) {
        using enum state;
        case unplugged:  // port > 0 if previous state was unplugging
        case connecting: // port is zero
        case connected:  // ...
                return true;
        case disconnected: // port > 0 if previous state was plugged
        case plugged:      // port > 0
        case unplugging:   // ...
        default:
                return false;
        }
}

template<typename T>
requires std::three_way_comparable<T>
auto as_set(_In_ std::vector<T> v)
{
        return std::set<T>(std::make_move_iterator(v.begin()),
                           std::make_move_iterator(v.end()));
}

void log(_In_ const device_state &st)
{
        auto &d = st.device;
        auto &loc = d.config.location;

        wxString recv_mode = to_config_string(d.config.recv_mode);
        wxString iso_mode = to_config_string(d.config.iso_mode);

        auto s = std::format("{}:{}/{} {}, port {}, devid {:x}, speed {}, vid {:x}, pid {:x}, serial '{}', {}, {}, reconnect {}, source {:x}",
                              loc.hostname, loc.service, loc.busid, vhci::get_state_str(st.state), d.port, d.devid,
                              static_cast<int>(d.speed), d.vendor, d.product, d.config.serial,
                              recv_mode.utf8_string(), iso_mode.utf8_string(), d.config.reconnect, st.source_id);

        wxLogVerbose(L"%s", wxString::FromUTF8(s));
}

void log(_In_ const wxTreeListCtrl &tree, _In_ wxTreeListItem dev, _In_ const wxString &prefix)
{
        auto server = tree.GetItemParent(dev);
        auto &url = tree.GetItemText(server);

        auto s = wxString::Format(
                        L"%s:%s/%s, port '%s', devid '%s', speed '%s', vendor '%s', product '%s', "
                        L"serial '%s', state '%s', auto '%s', reconnect '%s', mode '%s', iso '%s', notes '%s', source '%s'",
                        prefix, url,
                        tree.GetItemText(dev, COL_BUSID),
                        tree.GetItemText(dev, COL_PORT),
                        tree.GetItemText(dev, COL_DEVID),
                        tree.GetItemText(dev, COL_SPEED),
                        tree.GetItemText(dev, COL_VENDOR),
                        tree.GetItemText(dev, COL_PRODUCT),
                        tree.GetItemText(dev, COL_SERIAL),
                        tree.GetItemText(dev, COL_STATE),
                        tree.GetItemText(dev, COL_PERSISTENT),
                        tree.GetItemText(dev, COL_RECONNECT),
                        tree.GetItemText(dev, COL_RECEIVE_MODE),
                        tree.GetItemText(dev, COL_ISOLATION),
                        tree.GetItemText(dev, COL_NOTES),
                        tree.GetItemText(dev, COL_SOURCE_ID));

        wxLogVerbose(L"%s", s);
}

auto load_license()
{
        win::Resource r(GetModuleHandle(nullptr), MAKEINTRESOURCE(IDR_LICENSE), RT_RCDATA);
        if (!r) {
                auto err = GetLastError();
                return wxString::Format(_("Cannot load license resource\nError %lu\n%s"), err, wxSysErrorMsg(err));
        }

        auto txt = r.str();
        return wxString::FromAscii(txt.data(), txt.size());
}

/*
 * COL_RECONNECT, COL_SERIAL, COL_RECEIVE_MODE, COL_ISOLATION are present in saved and persistent.
 */
constexpr auto g_saved_rw_flags = mkflags({COL_RECONNECT, COL_NOTES, COL_SERIAL, COL_RECEIVE_MODE, COL_ISOLATION});
constexpr auto g_saved_ro_flags = get_saved_flags() & ~g_saved_rw_flags;
constexpr auto g_pers_all_flags = mkflags({COL_PERSISTENT, COL_RECONNECT, COL_SERIAL, COL_RECEIVE_MODE, COL_ISOLATION});

static_assert(!(get_saved_flags() & mkflag(COL_PERSISTENT)));

auto update_from_saved(
        _Inout_ device_columns &dc, _In_ unsigned int flags,
        _In_ unsigned int mask, _In_ const std::set<device_columns> &saved)
{
        wxASSERT(mask && !(mask & ~get_saved_flags()));

        if (auto i = saved.find(dc); i != saved.end()) {
                for (auto [dummy, col]: get_saved_keys()) {
                        if (auto bit = mkflag(col); mask & bit) {
                                dc[col] = (*i)[col];
                                flags |= bit;
                        }
                }
        }

        return flags;
}

auto update_from_persistent(
        _Inout_ device_columns &dc, _In_ unsigned int flags,
        _In_ unsigned int mask, _In_ const std::set<device_config> &persistent)
{
        wxASSERT(mask && !(mask & ~g_pers_all_flags));

        if (persistent.empty()) {
                return flags;
        }

        auto key = make_device_config(dc);

        if (auto pd = persistent.find(key); pd != persistent.end()) {

                if (mask & mkflag(COL_PERSISTENT)) {
                        dc[COL_PERSISTENT] = to_check_string(true);
                        wxASSERT(!(flags & mkflag(COL_PERSISTENT)));
                        flags |= mkflag(COL_PERSISTENT);
                }

                if (mask & mkflag(COL_RECONNECT)) {
                        dc[COL_RECONNECT] = to_check_string(pd->reconnect);
                        wxASSERT(flags & mkflag(COL_RECONNECT));
                }

                if (mask & mkflag(COL_SERIAL)) {
                        dc[COL_SERIAL] = wxString::FromUTF8(pd->serial);
                        flags |= mkflag(COL_SERIAL);
                }

                if (mask & mkflag(COL_RECEIVE_MODE)) {
                        dc[COL_RECEIVE_MODE] = to_string(pd->recv_mode);
                        wxASSERT(flags & mkflag(COL_RECEIVE_MODE));
                }

                if (mask & mkflag(COL_ISOLATION)) {
                        dc[COL_ISOLATION] = to_string(pd->iso_mode);
                        wxASSERT(flags & mkflag(COL_ISOLATION));
                }
        }

        return flags;
}

using predicate_f = std::function<bool(const wxTreeListCtrl&, wxTreeListItem)>;

auto is_server(_In_ const wxTreeListCtrl &tree, _In_ wxTreeListItem item) // predicate_f
{
        return tree.GetItemParent(item) == tree.GetRootItem();
}

/*
 * @see is_empty(_In_ const device_columns &dc)
 * @see is_empty(_In_ const imported_device &d)
 */
auto is_empty(_In_ const wxTreeListCtrl &tree, _In_ wxTreeListItem dev) // predicate_f
{
        auto &s = tree.GetItemText(dev, COL_DEVID);
        return s.empty();
}

auto is_server_or_empty(_In_ const wxTreeListCtrl &tree, _In_ wxTreeListItem item) // predicate_f
{
        return is_server(tree, item) || is_empty(tree, item);
}

auto get_devices(
        _In_ const wxTreeListCtrl &tree, _In_ const predicate_f &except_for = is_server_or_empty)
{
        wxTreeListItems v;

        for (auto item = tree.GetFirstItem(); item.IsOk(); item = tree.GetNextItem(item)) {
                if (!except_for(tree, item)) {
                        v.push_back(item);
                }
        }

        return v;
}

auto get_selected_devices(
        _In_ const wxTreeListCtrl &tree, _In_ const predicate_f &except_for = is_server_or_empty)
{
        wxTreeListItems v;
        tree.GetSelections(v);

        auto pred = [except_for, &tree] (auto &item) { return except_for(tree, item); };
        std::erase_if(v, pred);

        return v;
}

auto make_device_config(
        _In_ const wxTreeListCtrl &tree, _In_ wxTreeListItem server, _In_ wxTreeListItem device)
{
        device_columns dc;
        get_url(dc) = tree.GetItemText(server);

        for (auto col: { COL_BUSID, COL_SERIAL, COL_RECEIVE_MODE, COL_ISOLATION, COL_RECONNECT }) {
                dc[col] = tree.GetItemText(device, col);
        }

        return usbip::make_device_config(dc);
}

/*
 * Opens separate handle to avoid blocking the GUI thread if an attach operation is in progress.
 */
std::set<device_config> get_persistent()
{
        auto dev = vhci::open();
        if (!dev) {
                auto err = GetLastError();
                wxLogVerbose(_("Could not open vhci device\nError %lu\n%s"), err, get_last_error_msg(err));
                return {};
        }

        auto v = vhci::get_persistent(dev.get());
        if (!v) {
                auto err = GetLastError();
                wxLogVerbose(_("Could not get persistent info\nError %lu\n%s"), err, get_last_error_msg(err));
                return {};
        }

        return as_set(std::move(*v));
}

auto get_saved()
{
        auto &cfg = *wxConfig::Get();

        auto path = cfg.GetPath();
        cfg.SetPath(g_key_devices);

        std::vector<device_columns> result;
        wxString name;
        long idx;

        for (auto ok = cfg.GetFirstGroup(name, idx); ok; cfg.SetPath(L".."), ok = cfg.GetNextGroup(name, idx)) {

                cfg.SetPath(name);

                device_columns dev;
                auto &url = get_url(dev);

                url = cfg.Read(g_key_url);
                if (url.empty()) {
                        continue;
                }

                for (auto [key, col] : get_saved_keys()) {
                        if (col == COL_RECONNECT) {
                                auto reconnect = cfg.ReadBool(key, true);
                                dev[col] = to_check_string(reconnect);
                        } else {
                                dev[col] = cfg.Read(key);
                        }
                }

                if (dev[COL_BUSID].empty()) {
                        continue;
                }

                auto recv_mode = to_receive_mode(dev[COL_RECEIVE_MODE]);
                dev[COL_RECEIVE_MODE] = to_string(recv_mode);

                auto iso_mode = to_isolation(dev[COL_ISOLATION]);
                dev[COL_ISOLATION] = to_string(iso_mode);

                result.push_back(std::move(dev));
        }

        cfg.SetPath(path);
        return result;
}

auto to_string(_In_ const wxTreeListCtrl &tree, _In_ wxTreeListItem dev)
{
        wxASSERT(tree.GetColumnCount() > COL_LAST_VISIBLE);

        wxString s;
        for (unsigned int n = COL_LAST_VISIBLE, i = 0; i <= n; ++i) {
                if (i) {
                        s += L',';
                } else if (auto server = tree.GetItemParent(dev); server.IsOk()) {
                        s += tree.GetItemText(server);
                        s += L'/';
                } else {
                        wxFAIL_MSG("server.IsOk");
                }
                s += tree.GetItemText(dev, i);
        }
        return s;
}

auto get_servers(_In_ const std::vector<device_columns> &devices)
{
        std::set<wxString> servers;

        for (wxString hostname, service; auto &dc: devices) {
                if (auto url = get_url(dc); split_server_url(url, hostname, service)) {
                        servers.insert(std::move(hostname));
                }
        }

        return servers;
}

auto get_exportable_devices(_In_ wxWindow *parent, _In_ const wxString &host, _In_ const wxString &port)
        -> std::optional<std::vector<usb_device>>
{
        std::optional<std::vector<usb_device>> devices;
        DWORD err{};

        auto f = [&devices, &err, host = host.utf8_string(), svc = port.utf8_string()] (std::stop_token stoken)
        {
                auto sock = connect(host, svc, stoken);
                if (!sock) {
                        err = GetLastError();
                        return;
                }

                std::stop_callback stop_cb(stoken, [s = sock.get()] noexcept { cancel_io(s); });

                devices = usbip::get_exportable_devices(sock.get());
                if (!devices) {
                        err = stoken.stop_requested() ? ERROR_CANCELLED : GetLastError();
                }
        };

        auto msg = wxString::Format(L"%s:%s", host, port);
        if (!run_cancellable(parent, msg, _("Querying devices"), std::move(f))) {
                return {};
        }

        switch (err) {
        case ERROR_SUCCESS:
                break;
        case WSA_E_CANCELLED:
        case ERROR_CANCELLED:
                return {};
        default:
                wxLogError(_("Could not query devices from %s:%s\nError %lu\n%s"),
                              host, port, err, get_last_error_msg(err));
                return {};
        }

        return devices;
}

void update_server_history(_Inout_ wxComboBox &cb, _In_ const wxString &host)
{
        if (cb.FindString(host) != wxNOT_FOUND) {
                // already exists
        } else if (cb.Append(host); cb.GetCount() > 32) {
                cb.Delete(0);
        }
}

bool equal_persistent(_In_ const std::vector<device_config> &a, _In_ const std::vector<device_config> &b)
{
        if (a.size() != b.size()) {
                return false;
        }

        auto sa = as_set(a);
        auto sb = as_set(b);
        if (sa.size() != a.size() || sb.size() != b.size() || sa.size() != sb.size()) {
                return false;
        }

        auto full_eq = [] (const device_config &x, const device_config &y) {
                return  x.location == y.location &&
                        x.serial == y.serial &&
                        x.recv_mode == y.recv_mode &&
                        x.iso_mode == y.iso_mode &&
                        x.user == y.user &&
                        x.reconnect == y.reconnect;
        };

        return std::equal(sa.begin(), sa.end(), sb.begin(), full_eq);
}

wxBitmapBundle get_save_persistent_bitmap()
{
        if (!is_current_process_admin()) {
                SHSTOCKICONINFO sii{ .cbSize = sizeof(sii) };
                if (SUCCEEDED(SHGetStockIconInfo(SIID_SHIELD, SHGSI_ICON | SHGSI_SMALLICON, &sii)) && sii.hIcon) {
                        wxIcon icon;
                        if (icon.CreateFromHICON(sii.hIcon)) {
                                return wxBitmapBundle::FromBitmap(wxBitmap(icon));
                        }
                        DestroyIcon(sii.hIcon);
                }
        }

        auto dark = wxSystemSettings::GetAppearance().IsDark();
        return wxBitmapBundle::FromSVGResource(wxASCII_STR(dark ? "save_svg_dark" : "save_svg"), {16, 16});
}

template<typename ToMode, typename ItemToMode>
void update_mode_radio_ui(
        _In_ const wxTreeListCtrl &tree,
        _Inout_ wxUpdateUIEvent &event,
        _In_ column_pos_t col,
        _In_ ToMode to_mode,
        _In_ ItemToMode item_to_mode)
{
        auto v = get_selected_devices(tree);
        event.Enable(!v.empty());

        if (v.empty()) {
                return;
        }

        auto first = to_mode(tree.GetItemText(v.front(), col));
        auto same = std::all_of(v.begin() + 1, v.end(), [&tree, col, &to_mode, first] (const auto &dev) {
                return to_mode(tree.GetItemText(dev, col)) == first;
        });

        if (same && item_to_mode(event.GetId()) == first) {
                event.Check(true);
        }
}

DWORD ensure_caller_sid(_Inout_ std::optional<std::string> &caller_sid)
{
        if (!caller_sid) {
                if (auto sid = get_current_user_sid()) {
                        caller_sid = std::move(*sid);
                } else {
                        return sid.error();
                }
        }
        return ERROR_SUCCESS;
}

} // namespace


class DeviceStateEvent : public wxEvent
{
public:
        DeviceStateEvent(_In_ device_state st) :
                wxEvent(0, EVT_DEVICE_STATE),
                m_state(std::move(st)) {}

        wxEvent *Clone() const override { return new DeviceStateEvent(*this); }

        auto& get() const noexcept { return m_state; }
        auto& get() noexcept { return m_state; }

private:
        device_state m_state;
};
wxDEFINE_EVENT(EVT_DEVICE_STATE, DeviceStateEvent);


MainFrame* MainFrame::create(_In_ Handle read, _In_ int appearance)
{
        auto frame = new MainFrame(std::move(read), appearance);

        frame->m_volume_isolator.start([frame] (int port, DWORD err) {
                frame->CallAfter([port, err] {
                        wxLogError(_("Storage volume isolation failed on port %d\nError %lu\n%s"),
                                   port, err, get_last_error_msg(err));
                });
        });

        frame->m_state_reader.start(
                [frame] (device_state st) {
                        frame->QueueEvent(new DeviceStateEvent(std::move(st)));
                },
                [frame] (const char *op, DWORD err) {
                        frame->CallAfter([op, err] {
                                wxLogError(_("%s error %lu\n%s"),
                                           wxString::FromAscii(op), err, get_last_error_msg(err));
                        });
                });

        return frame;
}

MainFrame::MainFrame(_In_ Handle read, _In_ int appearance) :
        Frame(nullptr),
        m_log(new LogWindow(this,
                m_menu_log->FindItem(ID_TOGGLE_LOG_WINDOW),
                m_menu_view->FindItem(wxID_ZOOM_IN),
                m_menu_view->FindItem(wxID_ZOOM_OUT),
                m_menu_view->FindItem(wxID_ZOOM_100))),
        m_state_reader(std::move(read))
{
        check_view_appearance(appearance);

        init();
        restore_state();
        post_refresh();
}

MainFrame::~MainFrame()
{
        stop_workers();
        enable_library_log(false);
        m_treeListCtrl->SetItemComparator(nullptr);
}

void MainFrame::stop_workers()
{
        m_state_reader.stop();
        m_volume_isolator.stop();
}

void MainFrame::check_view_appearance(_In_ int appearance)
{
        auto id = get_appearance_itemid(appearance);

        if (auto itm = m_view_appearance->FindItem(id); itm && itm->GetKind() == wxITEM_RADIO) {
                itm->Check();
        } else {
                wxLogError(_("View/Appearance: invalid appearance %d"), appearance);
        }
}

/*
 * Load all icon resolutions (16 to 256 px). wxIcon(name) defaults to the first
 * resource entry (256x256), which breaks notification tray rendering on Win11.
 */
void MainFrame::init()
{
        init_library_log();

        m_log->SetVerbose(true); // produce messages for wxLOG_Info
        m_log->SetLogLevel(DEFAULT_LOGLEVEL);

        auto app_name = wxGetApp().GetAppDisplayName();
        SetTitle(app_name);

        SetIcons(wxIconBundle(L"USBip", nullptr)); // see wusbip.rc

        if (auto cfg = wxConfig::Get()) {
                cfg->SetStyle(wxCONFIG_USE_LOCAL_FILE);
        }

        set_menu_columns_labels();
        init_file_menu();
        m_comboBoxServer->SetMaxLength(NI_MAXHOST);

        auto port = get_tcp_port();
        m_spinCtrlPort->SetValue(wxString::FromAscii(port)); // NI_MAXSERV

        init_tree_list();

        Bind(wxEVT_TIMER, &MainFrame::on_status_bar_timer, this);
        Bind(EVT_DEVICE_STATE, &MainFrame::on_device_state, this);
}

/*
 * FIXME: set first column bold.
 * FIXME: wxTreeListCtrl::OnMouseWheel event does not work if it is set in wxFormBuilder
 *
 * MEDIUM FOREST GREEN
 * FOREST GREEN
 * CADET BLUE
 * LIGHT STEEL BLUE
 * MEDIUM ORCHID
 */
void MainFrame::init_file_menu()
{
        auto *item = new wxMenuItem(m_menu_file, wxID_ANY,
                                    wxString(_("Save persistent")) + wxT('\t') + wxT("CTRL+ALT+S"),
                                    _("Save persistent (Auto) devices"), wxITEM_NORMAL);
        item->SetBitmaps(get_save_persistent_bitmap());

        if (size_t pos{}; m_menu_file->FindChildItem(wxID_SAVEAS, &pos)) {
                m_menu_file->Insert(pos + 1, item);
        } else {
                m_menu_file->Append(item);
        }

        m_menu_file->Bind(wxEVT_COMMAND_MENU_SELECTED, &MainFrame::on_save_persistent, this, item->GetId());
}

void MainFrame::init_tree_list()
{
        auto &tree = *m_treeListCtrl;
        auto &dv = *tree.GetDataView();

        tree.SetImages(get_tree_images());
        tree.SetItemComparator(&m_tree_cmp);

        tree.GetView()->Bind(wxEVT_MOUSEWHEEL, wxMouseEventHandler(MainFrame::on_tree_mouse_wheel), this);

        if (auto hdr = dv.GenericGetHeader()) {
                hdr->Bind(wxEVT_MOUSEWHEEL, wxMouseEventHandler(MainFrame::on_tree_mouse_wheel), this);
                if (auto colour = wxTheColourDatabase->Find(L"MEDIUM FOREST GREEN"); colour.IsOk()) { // for Light and Dark
                        hdr->SetForegroundColour(colour);
                }
        }
}

wxWithImages::Images MainFrame::get_tree_images()
{
        auto dark = wxSystemSettings::GetAppearance().IsDark();

        auto stock_bmp = wxArtProvider::GetBitmap(wxASCII_STR(wxART_GO_HOME), wxASCII_STR(wxART_LIST));
        auto size = stock_bmp.GetSize();

        return wxWithImages::Images {
                wxBitmapBundle::FromSVGResource(wxASCII_STR(dark ? "computer_svg_dark" : "computer_svg"), size),
                wxBitmapBundle::FromSVGResource(wxASCII_STR(dark ? "usb_svg_dark" : "usb_svg"), size)
        };

        static_assert(IMG_SERVER == 0);
        static_assert(IMG_DEVICE == 1);
}

void MainFrame::restore_state()
{
        wxPersistentRegisterAndRestore(this, L"MainFrame"); // @see persist.h
        wxPersistentRegisterAndRestore(m_treeListCtrl->GetDataView(), m_treeListCtrl->GetName());
}

void MainFrame::post_refresh()
{
        wxCommandEvent evt(wxEVT_COMMAND_MENU_SELECTED, wxID_REFRESH);
        wxASSERT(m_menu_devices->FindItem(wxID_REFRESH)); // command belongs to this menu
        wxPostEvent(m_menu_devices, evt);
}

void MainFrame::post_exit()
{
        wxCommandEvent evt(wxEVT_COMMAND_MENU_SELECTED, wxID_EXIT);
        wxPostEvent(m_menu_file, evt);
}

void MainFrame::on_close(wxCloseEvent &event)
{
        wxLogVerbose(wxString::FromAscii(__func__));
        wxASSERT(event.GetEventType() == wxEVT_CLOSE_WINDOW);

        if (m_close_to_tray && event.CanVeto()) {
                iconize_to_tray();
                event.Veto();
        } else {
                stop_workers();
                event.Skip();
        }
}

void MainFrame::on_exit(wxCommandEvent&)
{
        Close(true);
}

/*
 * Create bitmap bundle from all icon sizes so wxTaskBarIcon can pick/scale
 * the appropriate small metric size (SM_CXSMICON) instead of 256x256.
 */
void MainFrame::iconize_to_tray()
{
        auto &log = *m_log->GetFrame();

        if (!m_taskbar_icon) {
                m_taskbar_icon = std::make_unique<TaskBarIcon>();
        } else if (m_taskbar_icon->IsIconInstalled()) {
                wxASSERT(!IsShown());
                wxASSERT(!log.IsShown());
                return;
        }

        auto bundle = wxBitmapBundle::FromIconBundle(GetIcons());
        if (!bundle.IsOk()) {
                bundle = wxBitmapBundle::FromIconBundle(wxIconBundle(L"USBip", nullptr));
        }

        if (!m_taskbar_icon->SetIcon(bundle, GetTitle())) {
                wxLogError(_("Could not set taskbar icon"));
        } else {
                log.Hide();
                Hide();
        }
}

void MainFrame::notify_device_state(_In_ const device_state &st)
{
        if (st.state == state::plugged || st.state == state::connecting || st.state == state::connected) {
                auto &entry = m_device_isolation[st.device.config.location];
                entry.mode = st.device.config.iso_mode;
                if (!st.device.config.user.empty()) {
                        entry.user = st.device.config.user;
                }
        }

        if (st.state == state::plugged && st.device.port > 0) {
                m_volume_isolator.enqueue(st.device.port, st.source_id);
        } else if ((st.state == state::disconnected || st.state == state::unplugged) && st.device.port > 0) {
                m_volume_isolator.cleanup(st.device.port, st.source_id);
        }

        if (m_taskbar_icon && m_taskbar_icon->IsIconInstalled()) {
                if (std::chrono::steady_clock::now() - m_start_time > std::chrono::seconds(2)) {
                        auto s = wxString::FromAscii(vhci::get_state_str(st.state)) + L' ' + make_device_url(st.device.config.location);
                        m_taskbar_icon->show_balloon(s);
                }
        }
}

/*
 * GUI thread!
 * vhci::open() is used instead of get_vhci() becase of GUI thread locking:
 * 1. vhci:attach() is started in the separate thread.
 * 2. state::connecting is issued by the driver and on_device_state() is called in GUI thread.
 * 3. vhci::get_persistent() is called with the same HANDLE as vhci:attach().
 * 4. get_persistent() will be blocked as well as GUI thread until attach() is completed.
 * 5.The blocking will not happen if use different handles.
 */
void MainFrame::on_device_state(_In_ DeviceStateEvent &event)
{
        auto &tree = *m_treeListCtrl;
        wxWindowUpdateLocker locker(&tree);

        auto &st = event.get();
        log(st);
        notify_device_state(st);

        auto [dev, added] = find_or_add_device(st.device.config.location);

        if (added) {
                auto server = tree.GetItemParent(dev);
                auto &url = tree.GetItemText(server);
                auto &busid = tree.GetItemText(dev);
                wxLogVerbose(_("Added %s/%s"), url, busid);
        }

        if (st.state == state::disconnected && is_empty(tree, dev) && !is_checked(dev, COL_PERSISTENT)) { // connection has failed/closed
                wxLogVerbose(_("Transient device removed"));
                remove_device(dev);
                return;
        }

        if (auto &cur_id = tree.GetItemText(dev, COL_SOURCE_ID); cur_id.empty() || st.state == state::plugged) {
                // update state and source_id
        } else if (auto id = to_wxstring(st.source_id); id != cur_id) {
                wxLogVerbose(_("Skip event from source %s != %s"), id, cur_id);
                return;
        }

        if (st.state == state::disconnected || st.state == state::unplugged) { // could be the last event for the source
                st.source_id = 0; // clear COL_SOURCE_ID
        }

        auto [dc, flags] = make_device_columns(st);
        wxASSERT(flags);

        if (is_port_residual(st.state)) {
                dc[COL_PORT].clear();
                flags |= mkflag(COL_PORT);
        }

        if (added) { // COL_SERIAL, COL_RECEIVE_MODE are actual
                auto saved = as_set(get_saved());
                auto persistent = get_persistent();
                auto saved_mask = mkflag(COL_NOTES) | (is_empty(st.device) ? g_saved_ro_flags : 0U);
                flags = update_from_saved(dc, flags, saved_mask, saved);
                flags = update_from_persistent(dc, flags, mkflag(COL_PERSISTENT), persistent);
        }

        if (!added) {
                log(tree, dev, _("Before"));
        }

        update_device(dev, dc, flags);
        log(tree, dev, _("After"));
}

void MainFrame::on_has_devices_update_ui(wxUpdateUIEvent &event)
{
        auto v = get_devices(*m_treeListCtrl);
        event.Enable(!v.empty());
}

void MainFrame::on_has_selected_devices_update_ui(wxUpdateUIEvent &event)
{
        auto v = get_selected_devices(*m_treeListCtrl);
        event.Enable(!v.empty());
}

void MainFrame::on_has_any_selected_devices_update_ui(wxUpdateUIEvent &event)
{
        auto v = get_selected_devices(*m_treeListCtrl, is_server); // OK if is_empty()
        event.Enable(!v.empty());
}

void MainFrame::on_copy_rows(wxCommandEvent&)
{
        wxString rows;

        for (auto &tree = *m_treeListCtrl;
             auto &dev: get_selected_devices(tree, is_server)) {
                rows += to_string(tree, dev) + L'\n';
        }

        if (rows.empty()) {
                return;
        }

        wxLogVerbose(L"%s", rows);

        if (wxClipboardLocker lck; !lck) {
                wxLogError(_("Could not lock the clipboard"));
        } else if (auto data = std::make_unique<wxTextDataObject>(rows); wxTheClipboard->SetData(data.get())) {
                data.release();
        } else {
                wxLogError(_("Could not pass data to the clipboard"));
        }
}

void MainFrame::on_select_all(wxCommandEvent&)
{
        m_treeListCtrl->SelectAll();
}

wxTreeListItem MainFrame::get_edit_device()
{
        auto &tree = *m_treeListCtrl;
        wxTreeListItem item;

        if (auto v = get_selected_devices(tree); v.size() == 1) {
                item = v.front();
        }

        return item;
}

void MainFrame::on_edit_device_update_ui(wxUpdateUIEvent &event)
{
        auto item = get_edit_device();
        event.Enable(item.IsOk());
}

void MainFrame::edit_column_dlg(
        _In_ const wxString &title, _In_ column_pos_t col, _In_ int maxlen,
        _In_ const std::function<wxString (const wxString&)> &validator)
{
        auto dev = get_edit_device();
        if (!dev.IsOk()) {
                return;
        }

        auto &tree = *m_treeListCtrl;
        auto server = tree.GetItemParent(dev);

        auto &url = tree.GetItemText(server);
        auto &busid = tree.GetItemText(dev);
        auto caption = wxString::Format(_("%s for %s/%s"), title, url, busid);

        auto &vendor = tree.GetItemText(dev, COL_VENDOR);
        auto &product = tree.GetItemText(dev, COL_PRODUCT);
        auto message = wxString::Format(L"%s\n%s", vendor, product);

        for (auto value = tree.GetItemText(dev, col); ;) {

                wxTextEntryDialog dlg(this, message, caption, value, wxTextEntryDialogStyle);
                dlg.SetMaxLength(maxlen);

                if (dlg.ShowModal() != wxID_OK) {
                        break;
                }

                value = dlg.GetValue();

                if (!validator) {
                        //
                } else if (auto err = validator(value); !err.empty()) {
                        wxMessageDialog(this, err, title, wxICON_ERROR).ShowModal();
                        continue;
                }

                tree.SetItemText(dev, col, value);
                break;
        }
}

void MainFrame::on_edit_notes(wxCommandEvent&)
{
        enum { MAXLEN = 256 };
        edit_column_dlg(_("Notes"), COL_NOTES, MAXLEN, nullptr);
}

void MainFrame::on_edit_serial(wxCommandEvent&)
{
        auto validator = [] (const wxString &serial)
        {
                wxString err;
                if (auto s = serial.utf8_string(); !validate_device_serial(s)) {
                        err = get_last_error_msg();
                }
                return err;
        };

        auto maxlen = get_device_serial_maxlen();
        edit_column_dlg(_("Serial Number"), COL_SERIAL, maxlen, validator);
}

void MainFrame::on_edit_gen_serial(wxCommandEvent&)
{
        if (auto dev = get_edit_device(); dev.IsOk()) {
                auto s = generate_device_serial();
                auto ws = wxString::FromAscii(s.data(), s.size());
                m_treeListCtrl->SetItemText(dev, COL_SERIAL, ws);
        }
}

bool MainFrame::is_checked(_In_ wxTreeListItem device, _In_ column_pos_t col)
{
        auto &tree = *m_treeListCtrl;

        wxASSERT(tree.GetItemParent(device).IsOk()); // server
        wxASSERT(!tree.GetFirstChild(device).IsOk());

        auto &s = tree.GetItemText(device, col);
        return from_check_string(s);
}

void MainFrame::set_checked(_In_ wxTreeListItem device, _In_ column_pos_t col, _In_ bool checked)
{
        auto &tree = *m_treeListCtrl;

        wxASSERT(tree.GetItemParent(device).IsOk()); // server
        wxASSERT(!tree.GetFirstChild(device).IsOk());

        tree.SetItemText(device, col, to_check_string(checked));
}

void MainFrame::on_log_show_update_ui(wxUpdateUIEvent &event)
{
        auto f = m_log->GetFrame();
        event.Check(f->IsShown());
}

void MainFrame::on_log_show(wxCommandEvent &event)
{
        bool checked = event.GetInt();
        m_log->Show(checked);
}

void MainFrame::on_view_zebra_update_ui(wxUpdateUIEvent &event)
{
        auto &dv = *m_treeListCtrl->GetDataView();
        auto check = dv.HasFlag(wxDV_ROW_LINES);
        event.Check(check);
}

void MainFrame::set_view_zebra(_In_ bool enable)
{
        auto &dv = *m_treeListCtrl->GetDataView();
        if (enable != dv.HasFlag(wxDV_ROW_LINES)) {
                dv.ToggleWindowStyle(wxDV_ROW_LINES);
                dv.Refresh(false);
        }
}

void MainFrame::on_view_zebra(wxCommandEvent&)
{
        set_view_zebra(!m_treeListCtrl->GetDataView()->HasFlag(wxDV_ROW_LINES));
}

void MainFrame::on_log_verbose_update_ui(wxUpdateUIEvent &event)
{
        auto verbose = m_log->GetLogLevel() == VERBOSE_LOGLEVEL;
        event.Check(verbose);
}

void MainFrame::on_log_verbose(wxCommandEvent &event)
{
        bool checked = event.GetInt();
        m_log->SetLogLevel(checked ? VERBOSE_LOGLEVEL : DEFAULT_LOGLEVEL);
        if (!checked) {
                enable_library_log(false);
        }
}

void MainFrame::on_log_library_update_ui(wxUpdateUIEvent &event)
{
        auto verbose = m_log->GetLogLevel() == VERBOSE_LOGLEVEL;

        if (!verbose && is_library_log_enabled()) {
                enable_library_log(false);
        }

        event.Check(is_library_log_enabled());
        event.Enable(verbose);
}

void MainFrame::on_log_library(wxCommandEvent &event)
{
        bool checked = event.GetInt();
        enable_library_log(checked);
}

void MainFrame::on_start_in_tray_update_ui(wxUpdateUIEvent &event)
{
        event.Check(m_start_in_tray);
}

void MainFrame::on_start_in_tray(wxCommandEvent &event)
{
        bool checked = event.GetInt();
        m_start_in_tray = checked;
}

void MainFrame::on_close_to_tray_update_ui(wxUpdateUIEvent &event)
{
        event.Check(m_close_to_tray);
}

void MainFrame::on_close_to_tray(wxCommandEvent &event)
{
        bool checked = event.GetInt();
        m_close_to_tray = checked;
}

std::optional<std::string> MainFrame::find_cached_isolation_user(_In_ const device_location &loc) const
{
        if (auto it = m_device_isolation.find(loc);
            it != m_device_isolation.end() && it->second.mode == isolation::user && !it->second.user.empty()) {
                return it->second.user;
        }
        return std::nullopt;
}

std::string MainFrame::resolve_isolation_user(
        _In_ const device_config &dc,
        _In_opt_ const std::vector<imported_device> *imported,
        _In_opt_ const std::set<device_config> *persistent) const
{
        if (auto user = find_cached_isolation_user(dc.location)) {
                return *user;
        }

        if (imported) {
                for (const auto &d: *imported) {
                        if (d.config.location == dc.location && d.config.iso_mode == isolation::user) {
                                return d.config.user;
                        }
                }
        }

        if (persistent) {
                if (auto it = persistent->find(dc); it != persistent->end() && it->iso_mode == isolation::user) {
                        return it->user;
                }
        }

        return {};
}

DWORD MainFrame::attach(_In_ device_config cfg)
{
        if (cfg.location.hostname.empty() || cfg.location.service.empty()) {
                return ERROR_INVALID_PARAMETER;
        }

        if (cfg.iso_mode == isolation::user) {
                if (auto user = find_cached_isolation_user(cfg.location)) {
                        cfg.user = std::move(*user);
                } else if (auto persistent = get_persistent(); !persistent.empty()) {
                        cfg.user = resolve_isolation_user(cfg, nullptr, &persistent);
                }
        }

        auto msg = make_device_url(cfg.location);
        DWORD err = ERROR_CAN_NOT_COMPLETE;
        auto f = [this, &err, cfg = std::move(cfg), vhci = get_vhci().get()] (std::stop_token stoken)
        {
                auto port = vhci::attach(vhci, cfg);
                err = port > 0 ? ERROR_SUCCESS : GetLastError();

                if (!err) {
                        err = m_volume_isolator.isolate_sync(vhci, port, stoken);
                }
        };

        if (!run_cancellable(this, msg, _("Attaching"), std::move(f), cancel_vhci_io)) {
                return ERROR_CANCELLED;
        }

        return err;
}

void MainFrame::on_attach(wxCommandEvent&)
{
        wxLogVerbose(wxString::FromAscii(__func__));

        std::vector<device_config> items;

        for (auto &tree = *m_treeListCtrl; auto &dev: get_selected_devices(tree, is_server)) {
                auto server = tree.GetItemParent(dev);
                items.push_back(make_device_config(tree, server, dev));
        }

        for (auto &item: items) {
                auto url = make_device_url(item.location);
                if (auto err = attach(std::move(item))) {
                        if (!(err == ERROR_OPERATION_ABORTED || err == ERROR_CANCELLED)) {
                                wxLogError(_("Could not attach %s\nError %lu\n%s"),
                                              url, err, get_last_error_msg(err));
                        }
                        break;
                }
        }
}

void MainFrame::on_attach_stop(wxCommandEvent&)
{
        auto vhci = vhci::open();
        if (!vhci) {
                auto err = GetLastError();
                wxLogError(_("Could not open vhci device\nError %lu\n%s"), err, get_last_error_msg(err));
                return;
        }

        int total = 0;

        for (auto &tree = *m_treeListCtrl; auto &dev: get_selected_devices(tree, is_server)) {

                auto server = tree.GetItemParent(dev);
                auto pd = make_device_config(tree, server, dev);

                if (auto cnt = vhci::stop_attach_attempts(vhci.get(), &pd.location); cnt >= 0) {
                        total += cnt;
                        continue;
                }

                auto err = GetLastError();

                auto &url = tree.GetItemText(server);
                auto &busid = tree.GetItemText(dev);

                wxLogError(_("Could not stop attach attempts %s/%s\nError %lu\n%s"),
                              url, busid, err, get_last_error_msg(err));

                break;
        }

        set_status_text(wxString::Format(_("%d request(s) stopped"), total));
}

void MainFrame::on_attach_stop_all(wxCommandEvent&)
{
        auto vhci = vhci::open();
        if (!vhci) {
                auto err = GetLastError();
                wxLogError(_("Could not open vhci device\nError %lu\n%s"), err, get_last_error_msg(err));
                return;
        }

        if (auto cnt = vhci::stop_attach_attempts(vhci.get(), nullptr); cnt < 0) {
                auto err = GetLastError();
                wxLogError(_("Could not stop attach attempts\nError %lu\n%s"), err, get_last_error_msg(err));
        } else {
                set_status_text(wxString::Format(_("%d request(s) stopped"), cnt));
        }
}

/*
 * Opens separate handle to avoid blocking the GUI thread if an attach operation is in progress.
 */
DWORD MainFrame::detach(_In_ int port)
{
        wxLogVerbose(_("Detach port %d"), port);
        wxBusyCursor wait;

        auto dev = vhci::open();
        if (!dev) {
                return GetLastError();
        }

        if (!vhci::detach(dev.get(), port)) {
                return GetLastError();
        }

        return ERROR_SUCCESS;
}

void MainFrame::on_detach(wxCommandEvent&)
{
        for (auto &tree = *m_treeListCtrl; auto &dev: get_selected_devices(tree)) {

                if (auto port = get_port(dev); !port) {
                        //
                } else if (auto err = detach(port)) {
                        if (err != ERROR_OPERATION_ABORTED) {
                                wxLogError(_("Could not detach port %d\nError %lu\n%s"),
                                              port, err, get_last_error_msg(err));
                        }
                        break;
                }
        }
}

void MainFrame::on_detach_all(wxCommandEvent&)
{
        if (auto err = detach(vhci::port_all); err && err != ERROR_OPERATION_ABORTED) {
                wxLogError(_("Could not detach all devices\nError %lu\n%s"),
                              err, get_last_error_msg(err));
        }
}

wxTreeListItem MainFrame::find_or_add_server(_In_ const wxString &url)
{
        auto &tree = *m_treeListCtrl;
        wxTreeListItem server;

        for (auto item = tree.GetFirstItem(); item.IsOk(); item = tree.GetNextSibling(item)) {
                if (tree.GetItemText(item) == url) {
                        wxASSERT(is_server(tree, item));
                        return server = item;
                }
        }

        return server = tree.AppendItem(tree.GetRootItem(), url, IMG_SERVER, IMG_SERVER);
}

std::pair<wxTreeListItem, bool> MainFrame::find_or_add_device(_In_ const wxString &url, _In_ const wxString &busid)
{
        std::pair<wxTreeListItem, bool> res;

        auto &tree = *m_treeListCtrl;
        auto server = find_or_add_server(url);

        for (auto item = tree.GetFirstChild(server); item.IsOk(); item = tree.GetNextSibling(item)) {
                if (tree.GetItemText(item) == busid) {
                        return res = std::make_pair(item, false);
                }
        }

        auto device = tree.AppendItem(server, busid, IMG_DEVICE, IMG_DEVICE);

        if (!tree.IsExpanded(server)) {
                tree.Expand(server);
        }

        return res = std::make_pair(device, true);
}

std::pair<wxTreeListItem, bool> MainFrame::find_or_add_device(_In_ const device_location &loc)
{
        auto url = make_server_url(loc);
        auto busid = wxString::FromUTF8(loc.busid);

        return find_or_add_device(url, busid);
}

std::pair<wxTreeListItem, bool> MainFrame::find_or_add_device(_In_ const device_columns &dc)
{
        auto &url = get_url(dc);
        return find_or_add_device(url, dc[COL_BUSID]);
}

void MainFrame::remove_device(_In_ wxTreeListItem device)
{
        wxASSERT(device.IsOk());
        auto &tree = *m_treeListCtrl;

        auto server = tree.GetItemParent(device);
        tree.DeleteItem(device);

        if (auto child = tree.GetFirstChild(server); !child.IsOk()) { // has no children
                tree.DeleteItem(server);
        }
}

void MainFrame::update_device(_In_ wxTreeListItem device, _In_ const device_columns &dc, _In_ unsigned int flags)
{
        auto &tree = *m_treeListCtrl;

        wxASSERT(device.IsOk());
        wxASSERT(tree.GetItemText(device) == dc[COL_BUSID]);
        wxASSERT(tree.GetItemText(tree.GetItemParent(device)) == get_url(dc));

        if (!flags) {
                return;
        }

        for (int i = UPD_COL_FIRST; i <= UPD_COL_LAST; ++i) {
                auto col = static_cast<column_pos_t>(i);

                if (auto &new_val = dc[col]; (flags & mkflag(col)) && new_val != tree.GetItemText(device, col)) {
                        tree.SetItemText(device, col, new_val);
                }
        }
}

void MainFrame::on_help_about(wxCommandEvent&)
{
        auto &v = win::get_file_version();

        wxAboutDialogInfo d;

        d.SetVersion(wx_string(v.GetProductVersion()));
        d.SetDescription(wx_string(v.GetFileDescription()));
        d.SetCopyright(wx_string(v.GetLegalCopyright()));

        d.AddDeveloper(L"Vadym Hrynchyshyn\t<vadimgrn@gmail.com>");
        d.SetWebSite(L"https://github.com/vadimgrn/usbip-win2", _("GitHub project page"));

        d.SetLicence(load_license());
        //d.SetIcon();

        wxAboutBox(d, this);
}

void MainFrame::add_exported_devices(wxCommandEvent&)
{
        auto &cb = *m_comboBoxServer;

        auto host = cb.GetValue();
        if (host.empty()) {
                cb.SetFocus();
                return;
        }

        auto port = wxString::Format(L"%d", m_spinCtrlPort->GetValue());
        wxLogVerbose(L"%s, host='%s', port='%s'", wxString::FromAscii(__func__), host, port);

        if (auto devices = get_exportable_devices(this, host, port)) {
                add_devices(host.utf8_string(), port.utf8_string(), *devices);
                update_server_history(cb, host);
        }
}

void MainFrame::add_devices(
        _In_ const std::string &u8_host,
        _In_ const std::string &u8_port,
        _In_ const std::vector<usb_device> &devices)
{
        auto persistent = get_persistent();
        auto saved = as_set(get_saved());

        for (auto &device: devices) {

                device_state state {
                        .device = make_imported_device(u8_host, u8_port, device),
                };
                auto [dc, flags] = make_device_columns(state);

                wxASSERT(state.device.config.serial.empty());
                wxASSERT(!(flags & mkflag(COL_SERIAL)));

                wxASSERT(state.device.config.recv_mode == receive_mode::zero_copy);
                wxASSERT(flags & mkflag(COL_RECEIVE_MODE));
                wxASSERT(dc[COL_RECEIVE_MODE] == to_string(receive_mode::zero_copy));

                wxASSERT(state.device.config.iso_mode == isolation::none);
                wxASSERT(flags & mkflag(COL_ISOLATION));
                wxASSERT(dc[COL_ISOLATION] == to_string(isolation::none));

                wxASSERT(state.device.config.reconnect);
                wxASSERT(flags & mkflag(COL_RECONNECT));
                wxASSERT(dc[COL_RECONNECT] == to_check_string(true));

                auto [item, added] = find_or_add_device(dc);

                if (added) {
                        flags = update_from_saved(dc, flags, g_saved_rw_flags, saved);
                        flags = update_from_persistent(dc, flags, g_pers_all_flags, persistent);

                        if (auto pd = persistent.find(state.device.config); pd != persistent.end()) {
                                m_device_isolation[state.device.config.location] = { pd->iso_mode, pd->user };
                        } else {
                                m_device_isolation.erase(state.device.config.location);
                        }
                } else {
                        flags &= ~mkflags({COL_STATE, COL_RECONNECT, COL_RECEIVE_MODE, COL_ISOLATION, COL_SOURCE_ID}); // clear
                }

                update_device(item, dc, flags);
        }
}

void MainFrame::set_menu_columns_labels()
{
        constexpr auto cnt = COL_LAST_VISIBLE + 1;

        auto &menu = *m_menu_columns;
        wxASSERT(menu.GetMenuItemCount() == cnt);

        auto &view = *m_treeListCtrl->GetDataView();
        wxASSERT(cnt < view.GetColumnCount());

        for (auto pos = 0; pos < cnt; ++pos) {
                auto col = view.GetColumn(pos);
                auto title = col->GetTitle();

                if (auto item = menu.FindItemByPosition(pos); item->GetItemLabel() != title) {
                        item->SetItemLabel(title);
                }
        }
}

wxDataViewColumn* MainFrame::find_column(_In_ const wxString &title) const noexcept
{
        auto &view = *m_treeListCtrl->GetDataView();

        for (auto n = view.GetColumnCount(), pos = 0U; pos < n; ++pos) {
                if (auto col = view.GetColumn(pos); col->GetTitle() == title) {
                        return col;
                }
        }

        wxLogDebug(_("%s: column '%s' not found"), wxString::FromAscii(__func__), title);
        return nullptr;
}

wxDataViewColumn* MainFrame::find_column(_In_ int item_id) const noexcept
{
        if (auto item = m_menu_columns->FindItem(item_id)) {
                auto title = item->GetItemLabel();
                return find_column(title);
        }

        wxLogDebug(_("%s: item id '%d' not found"), wxString::FromAscii(__func__), item_id);
        return nullptr;
}

void MainFrame::on_view_column_update_ui(wxUpdateUIEvent &event)
{
        if (auto id = event.GetId(); auto col = find_column(id)) {
                event.Check(col->IsShown());
        }
}

void MainFrame::on_view_column(wxCommandEvent &event)
{
        if (auto id = event.GetId(); auto col = find_column(id)) {
                bool checked = event.GetInt();
                col->SetHidden(!checked);
        }
}

void MainFrame::on_item_activated(wxTreeListEvent &event)
{
        auto &tree = *m_treeListCtrl;

        if (auto item = event.GetItem(); is_server(tree, item)) {
                //
        } else if (auto &state = tree.GetItemText(item, COL_STATE); state == to_string(state::unplugged)) {
                on_attach(event);
        } else if (state == to_string(state::plugged)) {
                on_detach(event);
        }
}

void MainFrame::on_view_labels_update_ui(wxUpdateUIEvent &event)
{
        auto shown = m_auiToolBar->HasFlag(wxAUI_TB_TEXT);
        event.Check(shown);
}

void MainFrame::set_view_labels(_In_ bool show)
{
        auto &tb = *m_auiToolBar;
        if (show != tb.HasFlag(wxAUI_TB_TEXT)) {
                tb.ToggleWindowStyle(wxAUI_TB_TEXT);
                tb.Refresh(false);
        }
}

void MainFrame::on_view_labels(wxCommandEvent&)
{
        set_view_labels(!m_auiToolBar->HasFlag(wxAUI_TB_TEXT));
}

int MainFrame::get_port(_In_ wxTreeListItem dev) const
{
        auto &tree = *m_treeListCtrl;

        wxASSERT(!tree.GetFirstChild(dev).IsOk());
        auto &str = tree.GetItemText(dev, COL_PORT);

        int port;
        return str.ToInt(&port) ? port : 0;
}

void MainFrame::update_check_ui(_Inout_ wxUpdateUIEvent &event, _In_ column_pos_t col)
{
        auto v = get_selected_devices(*m_treeListCtrl);
        auto enabled = !v.empty();

        event.Enable(enabled);
        event.Check(enabled && std::all_of(v.begin(), v.end(), [this, col] (const auto &dev) {
                return is_checked(dev, col);
        }));
}

void MainFrame::toggle_check(_In_ column_pos_t col)
{
        auto v = get_selected_devices(*m_treeListCtrl);
        if (v.empty()) {
                return;
        }

        auto check = !std::all_of(v.begin(), v.end(), [this, col] (const auto &dev) {
                return is_checked(dev, col);
        });

        for (auto &dev: v) {
                set_checked(dev, col, check);
        }
}

void MainFrame::on_persistent_update_ui(wxUpdateUIEvent &event)
{
        update_check_ui(event, COL_PERSISTENT);
}

void MainFrame::on_persistent(wxCommandEvent&)
{
        toggle_check(COL_PERSISTENT);
}

void MainFrame::on_reconnect_update_ui(wxUpdateUIEvent &event)
{
        update_check_ui(event, COL_RECONNECT);
}

void MainFrame::on_reconnect(wxCommandEvent&)
{
        toggle_check(COL_RECONNECT);
}

receive_mode MainFrame::get_receive_mode(_In_ int item_id) noexcept
{
        switch (item_id) {
        case ID_RECV_LOW_LATENCY:
                return receive_mode::low_latency;
        case ID_RECV_ZERO_COPY:
        default:
                return receive_mode::zero_copy;
        }
}

void MainFrame::on_receive_mode_update_ui(wxUpdateUIEvent &event)
{
        update_mode_radio_ui(*m_treeListCtrl, event, COL_RECEIVE_MODE, to_receive_mode, get_receive_mode);
}

void MainFrame::on_receive_mode(wxCommandEvent &event)
{
        auto &val = to_string(get_receive_mode(event.GetId()));

        for (auto &tree = *m_treeListCtrl; auto &dev: get_selected_devices(tree)) {
                tree.SetItemText(dev, COL_RECEIVE_MODE, val);
        }
}

isolation MainFrame::get_isolation_mode(_In_ int item_id) noexcept
{
        switch (item_id) {
        case ID_ISOLATION_SESSION:
                return isolation::session;
        case ID_ISOLATION_USER:
                return isolation::user;
        case ID_ISOLATION_NONE:
        default:
                return isolation::none;
        }
}

void MainFrame::on_isolation_update_ui(wxUpdateUIEvent &event)
{
        update_mode_radio_ui(*m_treeListCtrl, event, COL_ISOLATION, to_isolation, get_isolation_mode);
}

void MainFrame::on_isolation(wxCommandEvent &event)
{
        auto mode = get_isolation_mode(event.GetId());
        auto &val = to_string(mode);

        for (auto &tree = *m_treeListCtrl; auto &dev: get_selected_devices(tree)) {
                tree.SetItemText(dev, COL_ISOLATION, val);

                auto server = tree.GetItemParent(dev);
                auto dc = make_device_config(tree, server, dev);
                m_device_isolation[dc.location].mode = mode;
        }
}

void MainFrame::save(_In_ const wxTreeListItems &devices)
{
        auto &cfg = *wxConfig::Get();
        auto path = cfg.GetPath();

        cfg.DeleteGroup(g_key_devices);
        cfg.SetPath(g_key_devices);

        auto &tree = *m_treeListCtrl;

        for (int cnt = 0; auto &dev: devices) {

                cfg.SetPath(wxString::Format(L"%d", ++cnt));

                auto server = tree.GetItemParent(dev);
                auto &url = tree.GetItemText(server);

                cfg.Write(g_key_url, url);

                for (auto [key, col] : get_saved_keys()) {

                        if (auto &value = tree.GetItemText(dev, col); col == COL_RECEIVE_MODE) {
                                auto m = to_receive_mode(value);
                                auto s = to_config_string(m);
                                cfg.Write(key, s);
                        } else if (col == COL_ISOLATION) {
                                auto m = to_isolation(value);
                                auto s = to_config_string(m);
                                cfg.Write(key, s);
                        } else if (col == COL_RECONNECT) {
                                auto r = from_check_string(value);
                                cfg.Write(key, r);
                        } else {
                                cfg.Write(key, value);
                        }
                }

                cfg.SetPath(L"..");
        }

        cfg.Flush();
        cfg.SetPath(path);

        set_status_text(wxString::Format(_("%zu device(s) saved"), devices.size()), std::chrono::seconds(30));
}

void MainFrame::on_save(wxCommandEvent&)
{
        auto devices = get_devices(*m_treeListCtrl);
        save(devices);
}

void MainFrame::on_save_selected(wxCommandEvent&)
{
        if (auto devices = get_selected_devices(*m_treeListCtrl); devices.empty()) {
                wxMessageBox(_("There are no selected devices"), _("Save selected"), wxICON_WARNING);
        } else {
                save(devices);
        }
}

std::expected<std::vector<device_config>, DWORD> MainFrame::collect_persistent_devices(
        _In_ HANDLE vhci,
        _In_ const std::set<device_config> &existing,
        _Inout_ std::optional<std::string> &caller_sid)
{
        auto imported = vhci::get_imported_devices(vhci);
        auto &tree = *m_treeListCtrl;
        std::vector<device_config> persistent;

        for (auto &dev: get_devices(tree, is_server)) {
                if (!is_checked(dev, COL_PERSISTENT)) {
                        continue;
                }

                auto server = tree.GetItemParent(dev);
                auto &url = tree.GetItemText(server);
                auto dc = make_device_config(tree, server, dev);

                if (dc.iso_mode == isolation::session) {
                        wxLogWarning(_("Device %s/%s is session-isolated and cannot be saved as persistent."),
                                     url, tree.GetItemText(dev));
                        continue;
                }

                if (!dc.reconnect) {
                        wxLogWarning(_("Device %s/%s has reconnect disabled and cannot be saved as persistent."),
                                     url, tree.GetItemText(dev));
                        continue;
                }

                if (dc.iso_mode == isolation::user) {
                        dc.user = resolve_isolation_user(dc, imported ? &*imported : nullptr, &existing);

                        if (dc.user.empty()) {
                                if (auto err = ensure_caller_sid(caller_sid)) {
                                        return std::unexpected(err);
                                }
                                dc.user = *caller_sid;
                        }
                }

                persistent.push_back(std::move(dc));
        }

        return persistent;
}

DWORD MainFrame::commit_persistent_devices(
        _In_ HANDLE vhci,
        _In_ const std::vector<device_config> &persistent,
        _Inout_ std::optional<std::string> &caller_sid)
{
        if (vhci::set_persistent(vhci, persistent)) {
                return ERROR_SUCCESS;
        }

        auto err = GetLastError();
        if (err != ERROR_ACCESS_DENIED) {
                return err;
        }

        if (auto sid_err = ensure_caller_sid(caller_sid)) {
                return sid_err;
        }

        return save_persistent_elevated(GetHWND(), *caller_sid, persistent);
}

void MainFrame::on_save_persistent(wxCommandEvent&)
{
        auto vhci = vhci::open();
        auto existing = vhci ? vhci::get_persistent(vhci.get()) : std::nullopt;
        if (!existing) {
                auto err = GetLastError();
                wxLogError(_("Could not save persistent info\nError %lu\n%s"), err, get_last_error_msg(err));
                return;
        }

        auto existing_set = as_set(*existing);
        std::optional<std::string> caller_sid;

        auto persistent = collect_persistent_devices(vhci.get(), existing_set, caller_sid);
        if (!persistent) {
                auto err = persistent.error();
                wxLogError(_("Could not save persistent info\nError %lu\n%s"), err, get_last_error_msg(err));
                return;
        }

        if (equal_persistent(*persistent, *existing)) {
                set_status_text(_("Persistent devices are up to date"), std::chrono::seconds(30));
                return;
        }

        switch (auto err = commit_persistent_devices(vhci.get(), *persistent, caller_sid)) {
        case ERROR_SUCCESS:
                for (const auto &d: *persistent) {
                        m_device_isolation[d.location] = { d.iso_mode, d.user };
                }
                set_status_text(wxString::Format(_("%zu persistent device(s) saved"), persistent->size()),
                                std::chrono::seconds(30));
                break;
        case ERROR_CANCELLED:
                set_status_text(_("Saving persistent devices canceled"), std::chrono::seconds(10));
                break;
        default:
                wxLogError(_("Could not save persistent info\nError %lu\n%s"), err, get_last_error_msg(err));
        }
}

void MainFrame::on_load(wxCommandEvent&)
{
        int cnt = 0;
        auto saved = get_saved();

        if (static bool once{}; !once) {
                once = true;
                for (auto &i: get_servers(saved)) {
                        m_comboBoxServer->Append(i);
                }
        }

        for (auto persistent = get_persistent(); auto &dc: saved) {

                auto flags = get_saved_flags();
                auto [dev, added] = find_or_add_device(dc);

                if (!(added || is_empty(*m_treeListCtrl, dev))) {
                        wxLogVerbose(_("Skip loading existing device %s/%s"), get_url(dc), dc[COL_BUSID]);
                        continue;
                }

                constexpr auto state_flag = mkflag(COL_STATE);
                static_assert(!(get_saved_flags() & state_flag));

                if (added || m_treeListCtrl->GetItemText(dev, COL_STATE).empty()) {
                        dc[COL_STATE] = to_string(state::unplugged);
                        flags |= state_flag;
                }

                flags = update_from_persistent(dc, flags, g_pers_all_flags, persistent);

                auto key = make_device_config(dc);
                if (auto pd = persistent.find(key); pd != persistent.end()) {
                        m_device_isolation[key.location] = { pd->iso_mode, pd->user };
                } else {
                        m_device_isolation.erase(key.location);
                }

                update_device(dev, dc, flags);
                ++cnt;
        }

        set_status_text(wxString::Format(_("%d device(s) loaded"), cnt), std::chrono::seconds(30));
}

void MainFrame::on_reload(wxCommandEvent &event)
{
        wxLogVerbose(wxString::FromAscii(__func__));

        auto &tree = *m_treeListCtrl;
        tree.DeleteAllItems();

        auto vhci = vhci::open();
        auto devices = vhci ? vhci::get_imported_devices(vhci.get()) : std::nullopt;
        if (!devices) {
                auto err = GetLastError();
                wxLogError(_("Could not get imported devices\nError %lu\n%s"), err, get_last_error_msg(err));
                return;
        }

        auto persistent = get_persistent();
        auto saved = as_set(get_saved());

        for (auto &dev: *devices) {
                m_device_isolation[dev.config.location] = {
                        dev.config.iso_mode,
                        dev.config.user
                };

                auto [item, added] = find_or_add_device(dev.config.location);
                wxASSERT(added);

                device_state st {
                        .device = std::move(dev),
                        .state = state::plugged
                };

                auto [dc, flags] = make_device_columns(st); // COL_SERIAL, COL_RECEIVE_MODE are actual

                flags = update_from_saved(dc, flags, mkflag(COL_NOTES), saved);
                flags = update_from_persistent(dc, flags, mkflag(COL_PERSISTENT), persistent);

                update_device(item, dc, flags);
        }

        if (static bool once; !once) {
                once = true;
                on_load(event);
        }
}

std::unique_ptr<wxMenu> MainFrame::create_menu(_In_ std::span<const menu_item_descr> items)
{
        auto menu = std::make_unique<wxMenu>();

        for (auto [id, src, handler]: items) {
                if (id == wxID_SEPARATOR) {
                        menu->AppendSeparator();
                } else if (src && clone_menu_item(*menu, id, *src) && handler) {
                        menu->Bind(wxEVT_COMMAND_MENU_SELECTED, handler, this, id);
                }
        }

        return menu;
}

std::unique_ptr<wxMenu> MainFrame::create_tree_popup_menu()
{
        const menu_item_descr separator {wxID_SEPARATOR, nullptr, nullptr};

        const auto items = std::to_array<menu_item_descr>({
                { wxID_SELECTALL, m_menu_edit, &MainFrame::on_select_all },
                { wxID_COPY, m_menu_edit, &MainFrame::on_copy_rows },
                { wxID_SAVEAS, m_menu_file, &MainFrame::on_save_selected },
                separator,
                { ID_EDIT_NOTES, m_menu_edit, &MainFrame::on_edit_notes },
                { ID_PERSISTENT, m_menu_edit, &MainFrame::on_persistent },
                { ID_RECONNECT, m_menu_edit, &MainFrame::on_reconnect },
                separator,
                { ID_RECV_ZERO_COPY, m_menu_edit, &MainFrame::on_receive_mode },
                { ID_RECV_LOW_LATENCY, m_menu_edit, &MainFrame::on_receive_mode },
                separator,
                { ID_ISOLATION_NONE, m_menu_edit, &MainFrame::on_isolation },
                { ID_ISOLATION_SESSION, m_menu_edit, &MainFrame::on_isolation },
                { ID_ISOLATION_USER, m_menu_edit, &MainFrame::on_isolation },
                separator,
                { ID_EDIT_SERIAL, m_menu_edit, &MainFrame::on_edit_serial },
                { ID_EDIT_GEN_SERIAL, m_menu_edit, &MainFrame::on_edit_gen_serial },
        });

        return create_menu(items);
}

void MainFrame::on_item_context_menu(wxTreeListEvent&)
{
        if (!m_tree_popup_menu) {
                m_tree_popup_menu = create_tree_popup_menu();
        }

        PopupMenu(m_tree_popup_menu.get());
}

/*
 * @see wxConfig::Get()->DeleteAll()
 */
void MainFrame::on_view_reset(wxCommandEvent&)
{
        wxMessageDialog dlg(this, _("Reset all settings and restart the app?"), _("Reset settings"),
                wxOK | wxCANCEL | wxCANCEL_DEFAULT | wxICON_WARNING | wxCENTRE);

        if (dlg.ShowModal() != wxID_OK) {
                return;
        }

        wxPersistenceManager::Get().DisableSaving();
        if (auto cfg = wxConfig::Get()) {
                cfg->DeleteGroup(L"Persistent_Options"); // FIXME: private key, defined in src\msw\regconf.cpp
        }
        wxGetApp().delete_appearance();

        wchar_t** argv = wxGetApp().argv;

        switch (wxExecute(argv)) {
        case 0: // the command could not be executed
        case -1: // can happen when using DDE under Windows for command execution
                wxLogError(_("Could not relaunch itself, please restart the app"));
                break;
        default:
                post_exit();
        }
}

void MainFrame::on_help_about_lib(wxCommandEvent&)
{
        wxInfoMessageBox(this);
}

void MainFrame::on_frame_mouse_wheel(wxMouseEvent &event)
{
        on_tree_mouse_wheel(event);
}

void MainFrame::on_tree_mouse_wheel(_In_ wxMouseEvent &event)
{
        if (auto dir = event.GetWheelRotation();
            dir && event.GetModifiers() == wxMOD_CONTROL && event.GetWheelAxis() == wxMOUSE_WHEEL_VERTICAL) {
                change_font_size(m_treeListCtrl, dir);
        } else {
                event.Skip();
        }
}

void MainFrame::on_view_font_increase(wxCommandEvent&)
{
        change_font_size(m_treeListCtrl, 1);
}

void MainFrame::on_view_font_decrease(wxCommandEvent&)
{
        change_font_size(m_treeListCtrl, -1);
}

void MainFrame::on_view_font_default(wxCommandEvent&)
{
        change_font_size(m_treeListCtrl, 0);
}

void MainFrame::on_view_appearance(wxCommandEvent &event)
{
        auto val = get_appearance_value(event.GetId());
        wxGetApp().write_appearance(val);

        wxLogStatus(_("Restart the app to change the appearance"));
}

void MainFrame::set_status_text(
        _In_ const wxString &text, _In_ std::chrono::seconds duration, _In_ bool verbose_log)
{
        if (verbose_log) {
                wxLogVerbose(L"%s", text);
        }

        if (auto ms = duration_cast<std::chrono::milliseconds>(duration).count(); m_status_bar_timer.StartOnce(ms)) {
                m_statusBar->PushStatusText(text);
                ++m_status_text_pushes;
        } else {
                wxLogDebug(_("Could not start status bar timer"));
        }
}

void MainFrame::on_status_bar_timer(wxTimerEvent&)
{
        for (int i = 0; i < m_status_text_pushes; ++i) {
                m_statusBar->PopStatusText();
        }

        m_status_text_pushes = 0;
}
