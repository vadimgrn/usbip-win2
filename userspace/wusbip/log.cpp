/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "log.h"
#include "font.h"

#include <libusbip/output.h>

#include <wx/frame.h>
#include <wx/menuitem.h>
#include <wx/textctrl.h>
#include <wx/persist/toplevel.h>

#include <atomic>
#include <memory>
#include <vector>

namespace
{

std::atomic<bool> g_library_log_enabled{};

} // namespace


LogWindow::LogWindow(
        _In_ wxWindow *parent,
        _In_ const wxMenuItem *log_toggle,
        _In_ const wxMenuItem *font_incr,
        _In_ const wxMenuItem *font_decr,
        _In_ const wxMenuItem *font_dflt
) :
        wxLogWindow(parent, _("Log records"), false)
{
        wxASSERT(log_toggle);
        wxASSERT(font_incr);
        wxASSERT(font_decr);
        wxASSERT(font_dflt);

        set_accelerators(log_toggle, font_incr, font_decr, font_dflt);
        auto wnd = GetFrame();

        wnd->Bind(wxEVT_COMMAND_MENU_SELECTED, &LogWindow::on_font_increase, this, font_incr->GetId());
        wnd->Bind(wxEVT_COMMAND_MENU_SELECTED, &LogWindow::on_font_decrease, this, font_decr->GetId());
        wnd->Bind(wxEVT_COMMAND_MENU_SELECTED, &LogWindow::on_font_default, this, font_dflt->GetId());

        if (m_ctrl) {
                m_ctrl->Bind(wxEVT_MOUSEWHEEL, &LogWindow::on_mouse_wheel, this);
        }

        wxPersistentRegisterAndRestore(wnd, wxString::FromAscii(__func__));

        if (m_ctrl && wxSystemSettings::GetAppearance().IsDark()) {
                m_ctrl->SetDefaultStyle(*wxWHITE);
        }
}

wxTextCtrl* LogWindow::do_get_control()
{
        if (auto fr = GetFrame()) {
                for (auto child: fr->GetChildren()) {
                        if (auto ctrl = wxDynamicCast(child, wxTextCtrl)) {
                                return ctrl;
                        }
                }
        }

        wxASSERT(!"wxTextCtrl not found");
        return nullptr;
}

wxFont LogWindow::get_font() const
{
        if (!(GetFrame() && m_ctrl)) {
                return *wxNORMAL_FONT;
        }

        auto &attr = m_ctrl->GetDefaultStyle();
        auto font = attr.GetFont();

        if (!font.IsOk()) { // assertion failure in wxWidgets during closing the app
                font = *wxNORMAL_FONT;
        }

        return font;
}

int LogWindow::get_font_size() const
{
        return get_font().GetPointSize();
}

bool LogWindow::set_font_size(_In_ int pt)
{
        if (!(pt > 0 && m_ctrl && GetFrame())) {
                return false;
        }

        wxTextAttr attr;
        attr.SetFontPointSize(pt);

        auto end = m_ctrl->GetLastPosition();

        return m_ctrl->SetStyle(0, end, attr) && // for existing lines
               m_ctrl->SetDefaultStyle(attr); // for new lines
}

void LogWindow::set_accelerators(
        _In_ const wxMenuItem *log_toggle,
        _In_ const wxMenuItem *font_incr,
        _In_ const wxMenuItem *font_decr,
        _In_ const wxMenuItem *font_dflt)
{
        std::vector<wxAcceleratorEntry> entries;
        entries.reserve(4);

        auto add_entry = [&entries](_In_ const wxMenuItem *item, _In_ int cmd) {
                if (std::unique_ptr<wxAcceleratorEntry> accel{item->GetAccel()}) {
                        entries.emplace_back(accel->GetFlags(), accel->GetKeyCode(), cmd);
                }
        };

        add_entry(log_toggle, wxID_CLOSE);
        add_entry(font_incr, font_incr->GetId());
        add_entry(font_decr, font_decr->GetId());
        add_entry(font_dflt, font_dflt->GetId());

        if (!entries.empty()) {
                wxAcceleratorTable table(static_cast<int>(entries.size()), entries.data());
                GetFrame()->SetAcceleratorTable(table);
        }
}

void LogWindow::DoLogRecord(_In_ wxLogLevel level, _In_ const wxString &msg, _In_ const wxLogRecordInfo &info)
{
        bool pass{};
        auto verbose = level == wxLOG_Info;

        if (verbose) {
                pass = IsPassingMessages();
                PassMessages(false);
        }

        wxLogWindow::DoLogRecord(level, msg, info);

        if (verbose) {
                PassMessages(pass);
        }
}

void LogWindow::change_font_size(_In_ int dir)
{
        auto font = get_font();
        usbip::change_font_size(font, dir);
        set_font_size(font.GetPointSize());
}

void LogWindow::on_font_increase(_In_ wxCommandEvent&)
{
        change_font_size(1);
}

void LogWindow::on_font_decrease(_In_ wxCommandEvent&)
{
        change_font_size(-1);
}

void LogWindow::on_font_default(_In_ wxCommandEvent&)
{
        change_font_size(0);
}

void LogWindow::on_mouse_wheel(_In_ wxMouseEvent &event)
{
        wxASSERT(event.GetEventObject() == m_ctrl.get());

        if (auto dir = event.GetWheelRotation();
            dir && event.GetModifiers() == wxMOD_CONTROL &&
            event.GetWheelAxis() == wxMOUSE_WHEEL_VERTICAL) {
                change_font_size(dir);
        } else {
                event.Skip();
        }
}

/*
 * wxLogXXX throws exception 'Incorrect format specifier' if use something like wxLogXXX(get_str())
 * and get_str() result contains '%'.
 * wxLogVerbose(L"lib: " + wxString::FromUTF8(s)) can throw exception for this reason too.
 */
void usbip::init_library_log()
{
        auto f = [] (auto s)
        {
                if (g_library_log_enabled.load(std::memory_order_relaxed)) {
                        wxLogVerbose(L"lib: %s", wxString::FromUTF8(s)); // see comments
                }
        };

        libusbip::set_debug_output(std::move(f));
}

void usbip::enable_library_log(_In_ bool enable) noexcept
{
        g_library_log_enabled.store(enable, std::memory_order_relaxed);
}

bool usbip::is_library_log_enabled() noexcept
{
        return g_library_log_enabled.load(std::memory_order_relaxed);
}
