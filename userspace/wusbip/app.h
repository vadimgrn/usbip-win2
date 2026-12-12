/*
 * Copyright (c) 2023-2026 Vadym Hrynchyshyn <vadimgrn@gmail.com>
 */

#pragma once

#include <wx/app.h>
#include <optional>

class App : public wxApp
{
public:
        App();

        bool OnInit() override;
        int OnRun() override;
        void write_appearance(_In_ int val);
        void delete_appearance();

private:
        static inline auto &m_appearance = L"Appearance";
        std::optional<int> m_helper_exit_code;

        void set_names();
        Appearance set_appearance();
        void on_end_session(_In_ wxCloseEvent &event);
};

wxDECLARE_APP(App);
