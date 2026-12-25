/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include "frame.h"
#include "device_columns.h"
#include "device_state_reader.h"
#include "tree_comparator.h"
#include "volume_isolator.h"

#include <libusbip/vhci.h>
#include <libusbip/remote.h>

#include <expected>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <tuple>
#include <utility>
#include <chrono>

class LogWindow;
class TaskBarIcon;
class wxDataViewColumn;

class DeviceStateEvent;
wxDECLARE_EVENT(EVT_DEVICE_STATE, DeviceStateEvent);


class MainFrame : public Frame
{
public:
        [[nodiscard]] static MainFrame* create(_In_ usbip::Handle read, _In_ int appearance);
        ~MainFrame();

        auto start_in_tray() const noexcept { return m_start_in_tray; }
        void iconize_to_tray();

        void on_exit(wxCommandEvent &event) override;
        void on_detach_all(wxCommandEvent &event) override;

        void set_status_text(_In_ const wxString &text,
                _In_ std::chrono::seconds duration = std::chrono::seconds(10), _In_ bool verbose_log = true);

        void set_view_labels(_In_ bool show);
        void set_view_zebra(_In_ bool enable);

private:
        friend class TaskBarIcon;
        friend class wxPersistentMainFrame;

        MainFrame(_In_ usbip::Handle read, _In_ int appearance);

        enum { IMG_SERVER, IMG_DEVICE, IMG_CNT };

        bool m_start_in_tray{};
        bool m_close_to_tray{};

        LogWindow *m_log{};
        TreeListItemComparator m_tree_cmp;
        std::unique_ptr<TaskBarIcon> m_taskbar_icon;
        std::unique_ptr<wxMenu> m_tree_popup_menu;

        struct saved_isolation
        {
                usbip::isolation mode{usbip::isolation::none};
                std::string user;
        };

        struct location_less
        {
                bool operator()(_In_ const usbip::device_location &a, _In_ const usbip::device_location &b) const noexcept
                {
                        return std::tie(a.hostname, a.service, a.busid) <
                               std::tie(b.hostname, b.service, b.busid);
                }
        };

        DeviceStateReader m_state_reader;
        VolumeIsolator m_volume_isolator;
        std::map<usbip::device_location, saved_isolation, location_less> m_device_isolation;
        std::chrono::steady_clock::time_point m_start_time{std::chrono::steady_clock::now()};

        int m_status_text_pushes{};
        wxTimer m_status_bar_timer{this};

        static usbip::receive_mode get_receive_mode(_In_ int item_id) noexcept;
        static usbip::isolation get_isolation_mode(_In_ int item_id) noexcept;
        static wxWithImages::Images get_tree_images();

        void on_close(wxCloseEvent &event) override;
        void on_attach_stop_all(wxCommandEvent &event) override;
        void on_detach(wxCommandEvent &event) override;
        void on_reload(wxCommandEvent &event) override;
        void on_help_about(wxCommandEvent &event) override;
        void add_exported_devices(wxCommandEvent &event) override;
        void on_select_all(wxCommandEvent &event) override;
        void on_has_devices_update_ui(wxUpdateUIEvent &event) override;
        void on_has_selected_devices_update_ui(wxUpdateUIEvent &event) override;
        void on_has_any_selected_devices_update_ui(wxUpdateUIEvent &event) override;
        void on_persistent(wxCommandEvent &event) override;
        void on_persistent_update_ui(wxUpdateUIEvent &event) override;
        void on_receive_mode(wxCommandEvent &event) override;
        void on_receive_mode_update_ui(wxUpdateUIEvent &event) override;
        void on_isolation(wxCommandEvent &event) override;
        void on_isolation_update_ui(wxUpdateUIEvent &event) override;
        void on_item_context_menu(wxTreeListEvent &event) override;
        void on_view_reset(wxCommandEvent &event) override;
        void on_help_about_lib(wxCommandEvent&) override;
        void on_copy_rows(wxCommandEvent &event) override;
        void on_attach(wxCommandEvent&) override { attach(false); }
        void on_attach_once(wxCommandEvent&) override;
        void on_attach_stop(wxCommandEvent &event) override;

        void on_save(wxCommandEvent &event) override;
        void on_save_selected(wxCommandEvent &event) override;
        void on_save_persistent(wxCommandEvent &event);
        void on_load(wxCommandEvent &event) override;

        void on_view_zebra_update_ui(wxUpdateUIEvent &event) override;
        void on_view_zebra(wxCommandEvent &event) override;

        void on_log_show_update_ui(wxUpdateUIEvent &event) override;
        void on_log_show(wxCommandEvent &event) override;

        void on_log_library_update_ui(wxUpdateUIEvent &event) override;
        void on_log_library(wxCommandEvent &event) override;

        void on_log_verbose_update_ui(wxUpdateUIEvent &event) override;
        void on_log_verbose(wxCommandEvent &event) override;

        void on_view_column_update_ui(wxUpdateUIEvent &event) override;
        void on_view_column(wxCommandEvent &event) override;

        void on_start_in_tray_update_ui(wxUpdateUIEvent &event) override;
        void on_start_in_tray(wxCommandEvent &event) override;

        void on_close_to_tray_update_ui(wxUpdateUIEvent &event) override;
        void on_close_to_tray(wxCommandEvent &event) override;

        void on_device_state(_In_ DeviceStateEvent &event);
        void on_item_activated(wxTreeListEvent &event) override;

        void on_view_labels(wxCommandEvent &event) override;
        void on_view_labels_update_ui(wxUpdateUIEvent &event) override;

        void on_edit_device_update_ui(wxUpdateUIEvent &event) override;
        void on_edit_notes(wxCommandEvent &event) override;
        void on_edit_serial(wxCommandEvent &event) override;
        void on_edit_gen_serial(wxCommandEvent &event) override;

        void on_frame_mouse_wheel(wxMouseEvent &event) override;

        void on_view_font_increase(wxCommandEvent & event) override;
        void on_view_font_decrease(wxCommandEvent & event) override;
        void on_view_font_default(wxCommandEvent &event) override;

        void on_view_appearance(wxCommandEvent &event) override;
        void on_status_bar_timer(wxTimerEvent&);

        void edit_column_dlg(
                _In_ const wxString &title, _In_ usbip::column_pos_t col, _In_ int maxlen,
                _In_ const std::function<wxString (const wxString&)> &validator);

        void init();
        void init_file_menu();
        void check_view_appearance(_In_ int appearance);
        void init_tree_list();
        void restore_state();

        void stop_workers();
        void notify_device_state(_In_ const usbip::device_state &st);

        std::optional<std::string> find_cached_isolation_user(_In_ const usbip::device_location &loc) const;
        std::string resolve_isolation_user(
                _In_ const usbip::device_config &dc,
                _In_opt_ const std::vector<usbip::imported_device> *imported,
                _In_opt_ const std::set<usbip::device_config> *persistent) const;

        std::expected<std::vector<usbip::device_config>, DWORD> collect_persistent_devices(
                _In_ HANDLE vhci,
                _In_ const std::set<usbip::device_config> &existing,
                _Inout_ std::optional<std::string> &caller_sid);

        DWORD commit_persistent_devices(
                _In_ HANDLE vhci,
                _In_ const std::vector<usbip::device_config> &persistent,
                _Inout_ std::optional<std::string> &caller_sid);

        wxTreeListItem find_or_add_server(_In_ const wxString &url);

        std::pair<wxTreeListItem, bool> find_or_add_device(_In_ const wxString &url, _In_ const wxString &busid);
        std::pair<wxTreeListItem, bool> find_or_add_device(_In_ const usbip::device_location &loc);
        std::pair<wxTreeListItem, bool> find_or_add_device(_In_ const usbip::device_columns &dc);

        void remove_device(_In_ wxTreeListItem dev);

        DWORD detach(_In_ int port);
        void attach(_In_ bool once);

        DWORD attach(_In_ const wxString &url, _In_ const wxString &busid,
                     _In_ const wxString &serial, _In_ const wxString &recv_mode,
                     _In_ const wxString &iso_mode, _In_ bool once);

        void post_refresh();
        void post_exit();

        bool is_checked(_In_ wxTreeListItem device, _In_ usbip::column_pos_t col);
        void set_checked(_In_ wxTreeListItem device, _In_ usbip::column_pos_t col, _In_ bool checked);

        void update_device(_In_ wxTreeListItem device, _In_ const usbip::device_columns &dc, _In_ unsigned int flags);
        void add_devices(
                _In_ const std::string &u8_host,
                _In_ const std::string &u8_port,
                _In_ const std::vector<usbip::usb_device> &devices);

        wxDataViewColumn* find_column(_In_ const wxString &title) const noexcept;
        wxDataViewColumn* find_column(_In_ int item_id) const noexcept;
        void set_menu_columns_labels();

        int get_port(_In_ wxTreeListItem dev) const;
        wxTreeListItem get_edit_device();

        void save(_In_ const wxTreeListItems &devices);
        void on_tree_mouse_wheel(_In_ wxMouseEvent &event);

        using menu_item_descr = std::tuple<int, wxMenu*, decltype(&MainFrame::on_attach)>;
        std::unique_ptr<wxMenu> create_menu(_In_ std::span<const menu_item_descr> items);

        std::unique_ptr<wxMenu> create_tree_popup_menu();
};
