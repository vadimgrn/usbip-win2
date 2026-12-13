/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#include "app.h"
#include "elevated_persistent.h"
#include "utils.h"
#include "wusbip.h"

#include <libusbip/src/file_ver.h>
#include <wx/config.h>

namespace
{

using namespace usbip;

auto read_appearance(_In_ const wchar_t *key)
{
        using enum wxApp::Appearance;
        enum { Sys = static_cast<long>(System) };

        auto &cfg = *wxConfig::Get();
        auto val = cfg.ReadLong(key, Sys);

        if (!(val >= Sys && val <= static_cast<long>(Dark))) {
                wxLogDebug(_("Invalid value %s=%ld"), key, val);
                val = Sys;
        }

        return static_cast<wxApp::Appearance>(val);
}

auto init_mainframe(_In_ wxApp::Appearance app)
{
        wxString err;

        if (auto read = usbip::init(err) ? vhci::open(true) : Handle{}) {
                if (auto &frame = *MainFrame::create(std::move(read), static_cast<int>(app)); frame.start_in_tray()) {
                        frame.iconize_to_tray();
                } else {
                        frame.Show();
                }
                return true;
        }

        if (err.empty()) {
                err = get_last_error_msg();
        }

        wxSafeShowMessage(_("Fatal error"), err);
        return false;
}

} // namespace


App::App()
{
        Bind(wxEVT_END_SESSION, &App::on_end_session, this);
}

bool App::OnInit()
{
        if (argc == 3 && argv[1].IsSameAs(set_persistent_arg, false)) {
                m_helper_exit_code = static_cast<int>(run_set_persistent_helper(argv[2].wc_str()));
                return true;
        }

        if (!wxApp::OnInit()) {
                return false;
        }

        set_names();

        auto app = set_appearance();
        return init_mainframe(app);
}

int App::OnRun()
{
        if (m_helper_exit_code) {
                return *m_helper_exit_code;
        }

        return wxApp::OnRun();
}

void App::set_names()
{
        auto &v = win::get_file_version();

        SetAppName(wx_string(v.GetProductName()));
        SetVendorName(wx_string(v.GetCompanyName()));
}

auto App::set_appearance() -> Appearance
{
        auto app = read_appearance(m_appearance);

        if (auto res = SetAppearance(app); res != AppearanceResult::Ok) {
                wxLogError(_("SetAppearance(%d) error %d"), static_cast<int>(app), static_cast<int>(res));
        }

        return app;
}

void App::write_appearance(_In_ int val)
{
        if (auto &cfg = *wxConfig::Get(); !cfg.Write(m_appearance, val)) {
                wxLogError(_("Cannot write %s=%d"), m_appearance, val);
        }
}

void App::delete_appearance()
{
        if (auto cfg = wxConfig::Get()) {
                cfg->DeleteEntry(m_appearance);
        }
}

/*
 * wxEVT_CLOSE_WINDOW will not be sent to MainFrame, but worker threads must be joined.
 * @see MainFrame::on_close
 */
void App::on_end_session(_In_ wxCloseEvent&)
{
        if (auto wnd = GetMainTopWindow()) {
                wnd->Close(true);
        }
}

wxIMPLEMENT_APP(App);
