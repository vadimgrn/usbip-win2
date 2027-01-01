///////////////////////////////////////////////////////////////////////////
// C++ code generated with wxFormBuilder (version 4.2.1-ddd6fee7)
// http://www.wxformbuilder.org/
//
// PLEASE DO *NOT* EDIT THIS FILE!
///////////////////////////////////////////////////////////////////////////

#include "frame.h"

///////////////////////////////////////////////////////////////////////////

Frame::Frame( wxWindow* parent, wxWindowID id, const wxString& title, const wxPoint& pos, const wxSize& size, long style ) : wxFrame( parent, id, title, pos, size, style )
{
	#if wxCHECK_VERSION(3, 1, 3)
	[[maybe_unused]] auto pick_resname = [dark = wxSystemSettings::GetAppearance().IsDark()] (const auto& name, const auto& name_dark) -> decltype(auto)
	{
		return dark ? name_dark : name;
	};
	#else
	[[maybe_unused]] auto pick_resname = [] (const auto& name, const auto&) -> decltype(auto) { return name; };
	#endif

	this->SetSizeHints( wxDefaultSize, wxDefaultSize );
	m_mgr.SetManagedWindow(this);
	m_mgr.SetFlags(wxAUI_MGR_DEFAULT);

	m_statusBar = this->CreateStatusBar( 1, wxSTB_SIZEGRIP, wxID_ANY );
	m_menubar = new wxMenuBar( 0 );
	m_menu_file = new wxMenu();
	wxMenuItem* m_file_load;
	m_file_load = new wxMenuItem( m_menu_file, wxID_ANY, wxString( _("Load") ) + wxT('\t') + wxT("CTRL+L"), _("Load saved devices"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_file_load->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("save_alt_svg"), wxT("save_alt_svg_dark")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_file_load->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("save_alt_svg"), wxT("save_alt_svg_dark")), {16, 16} ) );
	#endif
	m_menu_file->Append( m_file_load );

	wxMenuItem* m_file_save;
	m_file_save = new wxMenuItem( m_menu_file, wxID_SAVE, wxString( _("Save") ) + wxT('\t') + wxT("CTRL+S"), _("Save devices"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_file_save->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("save_svg"), wxT("save_svg_dark")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_file_save->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("save_svg"), wxT("save_svg_dark")), {16, 16} ) );
	#endif
	m_menu_file->Append( m_file_save );

	wxMenuItem* m_file_save_selected;
	m_file_save_selected = new wxMenuItem( m_menu_file, wxID_SAVEAS, wxString( _("Save selected") ) + wxT('\t') + wxT("ALT+S"), _("Save selected devices"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_file_save_selected->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("SAVE_MULTIPLE_SVG"), wxT("SAVE_MULTIPLE_SVG_DARK")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_file_save_selected->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("SAVE_MULTIPLE_SVG"), wxT("SAVE_MULTIPLE_SVG_DARK")), {16, 16} ) );
	#endif
	m_menu_file->Append( m_file_save_selected );

	m_menu_file->AppendSeparator();

	wxMenuItem* m_file_start_in_tray;
	m_file_start_in_tray = new wxMenuItem( m_menu_file, wxID_ANY, wxString( _("Start in tray") ) , _("Show the app in the system tray at startup"), wxITEM_CHECK );
	m_menu_file->Append( m_file_start_in_tray );

	wxMenuItem* m_file_close_to_tray;
	m_file_close_to_tray = new wxMenuItem( m_menu_file, wxID_ANY, wxString( _("Close to tray") ) , _("Move  the app to the system tray instead of closing"), wxITEM_CHECK );
	m_menu_file->Append( m_file_close_to_tray );

	m_menu_file->AppendSeparator();

	wxMenuItem* m_file_exit;
	m_file_exit = new wxMenuItem( m_menu_file, wxID_EXIT, wxString( _("E&xit") ) , wxEmptyString, wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_file_exit->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("power_svg"), wxT("power_svg_dark")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_file_exit->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("power_svg"), wxT("power_svg_dark")), {16, 16} ) );
	#endif
	m_menu_file->Append( m_file_exit );

	m_menubar->Append( m_menu_file, _("File") );

	m_menu_edit = new wxMenu();
	wxMenuItem* m_select_all;
	m_select_all = new wxMenuItem( m_menu_edit, wxID_SELECTALL, wxString( _("Select all") ) + wxT('\t') + wxT("CTRL+A"), _("Select all devices"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_select_all->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("select_all_svg"), wxT("select_all_svg_dark")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_select_all->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("select_all_svg"), wxT("select_all_svg_dark")), {16, 16} ) );
	#endif
	m_menu_edit->Append( m_select_all );

	wxMenuItem* m_copy_rows;
	m_copy_rows = new wxMenuItem( m_menu_edit, wxID_COPY, wxString( _("Copy rows") ) + wxT('\t') + wxT("CTRL+C"), _("Copy selected rows to the clipboard"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_copy_rows->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("COPY_SVG"), wxT("COPY_SVG_DARK")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_copy_rows->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("COPY_SVG"), wxT("COPY_SVG_DARK")), {16, 16} ) );
	#endif
	m_menu_edit->Append( m_copy_rows );

	m_menu_edit->AppendSeparator();

	wxMenuItem* m_edit_notes;
	m_edit_notes = new wxMenuItem( m_menu_edit, ID_EDIT_NOTES, wxString( _("Notes") ) + wxT('\t') + wxT("CTRL+N"), _("Edit notes for the device"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_edit_notes->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("COMMENT_EDIT_SVG"), wxT("COMMENT_EDIT_SVG_DARK")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_edit_notes->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("COMMENT_EDIT_SVG"), wxT("COMMENT_EDIT_SVG_DARK")), {16, 16} ) );
	#endif
	m_menu_edit->Append( m_edit_notes );

	wxMenuItem* m_persistent;
	m_persistent = new wxMenuItem( m_menu_edit, ID_PERSISTENT, wxString( _("Persistent") ) + wxT('\t') + wxT("CTRL+P"), _("Persistent (Auto) for selected devices"), wxITEM_CHECK );
	m_menu_edit->Append( m_persistent );

	wxMenuItem* m_reconnect;
	m_reconnect = new wxMenuItem( m_menu_edit, ID_RECONNECT, wxString( _("Reconnect") ) , _("Reconnect automatically on attach failure or disconnect"), wxITEM_CHECK );
	m_menu_edit->Append( m_reconnect );

	m_menu_edit->AppendSeparator();

	wxMenuItem* m_recv_zero_copy;
	m_recv_zero_copy = new wxMenuItem( m_menu_edit, ID_RECV_ZERO_COPY, wxString( _("Zero Copy") ) , _("Zero-copy receive mode (storage, webcams, etc.)"), wxITEM_RADIO );
	m_menu_edit->Append( m_recv_zero_copy );

	wxMenuItem* m_recv_low_latency;
	m_recv_low_latency = new wxMenuItem( m_menu_edit, ID_RECV_LOW_LATENCY, wxString( _("Low Latency") ) , _("Low-latency receive mode (HID keyboard, mouse, etc.)"), wxITEM_RADIO );
	m_menu_edit->Append( m_recv_low_latency );

	m_menu_edit->AppendSeparator();

	wxMenuItem* m_isolation_none;
	m_isolation_none = new wxMenuItem( m_menu_edit, ID_ISOLATION_NONE, wxString( _("No Isolation") ) , _("No device isolation"), wxITEM_RADIO );
	m_menu_edit->Append( m_isolation_none );

	wxMenuItem* m_isolation_session;
	m_isolation_session = new wxMenuItem( m_menu_edit, ID_ISOLATION_SESSION, wxString( _("Session Isolation") ) , _("Isolate device to this session"), wxITEM_RADIO );
	m_menu_edit->Append( m_isolation_session );

	wxMenuItem* m_isolation_user;
	m_isolation_user = new wxMenuItem( m_menu_edit, ID_ISOLATION_USER, wxString( _("User Isolation") ) , _("Isolate device to this user"), wxITEM_RADIO );
	m_menu_edit->Append( m_isolation_user );

	m_menu_edit->AppendSeparator();

	wxMenuItem* m_edit_serial;
	m_edit_serial = new wxMenuItem( m_menu_edit, ID_EDIT_SERIAL, wxString( _("Serial Number") ) , _("Edit serial number for the device"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_edit_serial->SetBitmaps( wxNullBitmap );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_edit_serial->SetBitmap( wxNullBitmap );
	#endif
	m_menu_edit->Append( m_edit_serial );

	wxMenuItem* m_edit_gen_serial;
	m_edit_gen_serial = new wxMenuItem( m_menu_edit, ID_EDIT_GEN_SERIAL, wxString( _("Generate Serial") ) , _("Generate unique serial number"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_edit_gen_serial->SetBitmaps( wxNullBitmap );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_edit_gen_serial->SetBitmap( wxNullBitmap );
	#endif
	m_menu_edit->Append( m_edit_gen_serial );

	m_menubar->Append( m_menu_edit, _("Edit") );

	m_menu_view = new wxMenu();
	m_menu_columns = new wxMenu();
	wxMenuItem* m_menu_columnsItem = new wxMenuItem( m_menu_view, wxID_ANY, _("Columns"), wxEmptyString, wxITEM_NORMAL, m_menu_columns );
	#if (defined( __WXMSW__ ) || defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_menu_columnsItem->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("VIEW_COLUMNS_SVG"), wxT("VIEW_COLUMNS_SVG_DARK")), {16, 16} ) );
	#endif

	wxMenuItem* m_view_busid;
	m_view_busid = new wxMenuItem( m_menu_columns, wxID_ANY, wxString( _("?") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_columns->Append( m_view_busid );
	m_view_busid->Check( true );

	wxMenuItem* m_view_port;
	m_view_port = new wxMenuItem( m_menu_columns, wxID_ANY, wxString( _("?") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_columns->Append( m_view_port );
	m_view_port->Enable( false );
	m_view_port->Check( true );

	wxMenuItem* m_view_speed;
	m_view_speed = new wxMenuItem( m_menu_columns, wxID_ANY, wxString( _("?") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_columns->Append( m_view_speed );
	m_view_speed->Check( true );

	wxMenuItem* m_view_vendor;
	m_view_vendor = new wxMenuItem( m_menu_columns, wxID_ANY, wxString( _("?") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_columns->Append( m_view_vendor );
	m_view_vendor->Check( true );

	wxMenuItem* m_view_product;
	m_view_product = new wxMenuItem( m_menu_columns, wxID_ANY, wxString( _("?") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_columns->Append( m_view_product );
	m_view_product->Check( true );

	wxMenuItem* m_view_state;
	m_view_state = new wxMenuItem( m_menu_columns, wxID_ANY, wxString( _("?") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_columns->Append( m_view_state );
	m_view_state->Enable( false );
	m_view_state->Check( true );

	wxMenuItem* m_view_persistent;
	m_view_persistent = new wxMenuItem( m_menu_columns, wxID_ANY, wxString( _("?") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_columns->Append( m_view_persistent );
	m_view_persistent->Check( true );

	wxMenuItem* m_view_reconnect;
	m_view_reconnect = new wxMenuItem( m_menu_columns, wxID_ANY, wxString( _("?") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_columns->Append( m_view_reconnect );
	m_view_reconnect->Check( true );

	wxMenuItem* m_view_notes;
	m_view_notes = new wxMenuItem( m_menu_columns, wxID_ANY, wxString( _("?") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_columns->Append( m_view_notes );
	m_view_notes->Check( true );

	wxMenuItem* m_view_devid;
	m_view_devid = new wxMenuItem( m_menu_columns, wxID_ANY, wxString( _("?") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_columns->Append( m_view_devid );

	wxMenuItem* m_view_serial;
	m_view_serial = new wxMenuItem( m_menu_columns, wxID_ANY, wxString( _("?") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_columns->Append( m_view_serial );

	wxMenuItem* m_view_receive_mode;
	m_view_receive_mode = new wxMenuItem( m_menu_columns, wxID_ANY, wxString( _("?") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_columns->Append( m_view_receive_mode );

	wxMenuItem* m_view_isolation;
	m_view_isolation = new wxMenuItem( m_menu_columns, wxID_ANY, wxString( _("?") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_columns->Append( m_view_isolation );

	m_menu_view->Append( m_menu_columnsItem );

	m_view_appearance = new wxMenu();
	wxMenuItem* m_view_appearanceItem = new wxMenuItem( m_menu_view, wxID_ANY, _("Appearance"), wxEmptyString, wxITEM_NORMAL, m_view_appearance );
	#if (defined( __WXMSW__ ) || defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_view_appearanceItem->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("APPEARANCE_SVG"), wxT("APPEARANCE_SVG_DARK")), {16, 16} ) );
	#endif

	wxMenuItem* m_appearance_system;
	m_appearance_system = new wxMenuItem( m_view_appearance, wxID_FILE1, wxString( _("&System") ) , _("Windows default app appearance"), wxITEM_RADIO );
	m_view_appearance->Append( m_appearance_system );
	m_appearance_system->Check( true );

	wxMenuItem* m_appearance_light;
	m_appearance_light = new wxMenuItem( m_view_appearance, wxID_FILE2, wxString( _("&Light") ) , wxEmptyString, wxITEM_RADIO );
	#ifdef __WXMSW__
	m_appearance_light->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("APP_LIGHT_CHECKED_SVG"), wxT("APP_LIGHT_CHECKED_SVG_DARK")), {16, 16} ), wxBitmapBundle::FromSVGResource( pick_resname(wxT("APP_LIGHT_UNCHECKED_SVG"), wxT("APP_LIGHT_UNCHECKED_SVG_DARK")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_appearance_light->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("APP_LIGHT_CHECKED_SVG"), wxT("APP_LIGHT_CHECKED_SVG_DARK")), {16, 16} ) );
	#endif
	m_view_appearance->Append( m_appearance_light );

	wxMenuItem* m_appearance_dark;
	m_appearance_dark = new wxMenuItem( m_view_appearance, wxID_FILE3, wxString( _("&Dark") ) , wxEmptyString, wxITEM_RADIO );
	#ifdef __WXMSW__
	m_appearance_dark->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("APP_DARK_CHECKED_SVG"), wxT("APP_DARK_CHECKED_SVG_DARK")), {16, 16} ), wxBitmapBundle::FromSVGResource( pick_resname(wxT("APP_DARK_UNCHECKED_SVG"), wxT("APP_DARK_UNCHECKED_SVG_DARK")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_appearance_dark->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("APP_DARK_CHECKED_SVG"), wxT("APP_DARK_CHECKED_SVG_DARK")), {16, 16} ) );
	#endif
	m_view_appearance->Append( m_appearance_dark );

	m_menu_view->Append( m_view_appearanceItem );

	wxMenuItem* m_view_zebra;
	m_view_zebra = new wxMenuItem( m_menu_view, wxID_ANY, wxString( _("Alternate row colour") ) , _("Alternate row colour for the tree"), wxITEM_CHECK );
	m_menu_view->Append( m_view_zebra );

	wxMenuItem* m_view_labels;
	m_view_labels = new wxMenuItem( m_menu_view, wxID_ANY, wxString( _("Show toolbar labels") ) , wxEmptyString, wxITEM_CHECK );
	m_menu_view->Append( m_view_labels );
	m_view_labels->Check( true );

	m_menu_view->AppendSeparator();

	wxMenuItem* m_view_font_increase;
	m_view_font_increase = new wxMenuItem( m_menu_view, wxID_ZOOM_IN, wxString( _("Increase font size") ) + wxT('\t') + wxT("CTRL++"), _("Use Ctrl+Wheel as well"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_view_font_increase->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("TEXT_INCREASE_SVG"), wxT("TEXT_INCREASE_SVG_DARK")), {16, 16} ), wxNullBitmap );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_view_font_increase->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("TEXT_INCREASE_SVG"), wxT("TEXT_INCREASE_SVG_DARK")), {16, 16} ) );
	#endif
	m_menu_view->Append( m_view_font_increase );

	wxMenuItem* m_view_font_decrease;
	m_view_font_decrease = new wxMenuItem( m_menu_view, wxID_ZOOM_OUT, wxString( _("Decrease font size") ) + wxT('\t') + wxT("CTRL+-"), _("Use Ctrl+Wheel as well"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_view_font_decrease->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("TEXT_DECREASE_SVG"), wxT("TEXT_DECREASE_SVG_DARK")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_view_font_decrease->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("TEXT_DECREASE_SVG"), wxT("TEXT_DECREASE_SVG_DARK")), {16, 16} ) );
	#endif
	m_menu_view->Append( m_view_font_decrease );

	wxMenuItem* m_view_font_default;
	m_view_font_default = new wxMenuItem( m_menu_view, wxID_ZOOM_100, wxString( _("Default font size") ) + wxT('\t') + wxT("CTRL+0"), _("Set default font size"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_view_font_default->SetBitmaps( wxNullBitmap, wxNullBitmap );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_view_font_default->SetBitmap( wxNullBitmap );
	#endif
	m_menu_view->Append( m_view_font_default );

	m_menu_view->AppendSeparator();

	wxMenuItem* m_view_reset;
	m_view_reset = new wxMenuItem( m_menu_view, wxID_ANY, wxString( _("Reset settings") ) , _("Reset all settings"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_view_reset->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("replay_svg"), wxT("replay_svg_dark")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_view_reset->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("replay_svg"), wxT("replay_svg_dark")), {16, 16} ) );
	#endif
	m_menu_view->Append( m_view_reset );

	m_menubar->Append( m_menu_view, _("View") );

	m_menu_devices = new wxMenu();
	wxMenuItem* m_cmd_reload;
	m_cmd_reload = new wxMenuItem( m_menu_devices, wxID_REFRESH, wxString( _("Reload") ) + wxT('\t') + wxT("CTRL+R"), _("Show attached devices"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_cmd_reload->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("refresh_svg"), wxT("refresh_svg_dark")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_cmd_reload->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("refresh_svg"), wxT("refresh_svg_dark")), {16, 16} ) );
	#endif
	m_menu_devices->Append( m_cmd_reload );

	wxMenuItem* m_cmd_add;
	m_cmd_add = new wxMenuItem( m_menu_devices, wxID_ANY, wxString( _("A&dd") ) + wxT('\t') + wxT("CTRL+I"), _("Add remote devices"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_cmd_add->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("add_svg"), wxT("add_svg_dark")), {16, 16} ), wxNullBitmap );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_cmd_add->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("add_svg"), wxT("add_svg_dark")), {16, 16} ) );
	#endif
	m_menu_devices->Append( m_cmd_add );

	m_menu_devices->AppendSeparator();

	wxMenuItem* m_cmd_attach;
	m_cmd_attach = new wxMenuItem( m_menu_devices, ID_ATTACH, wxString( _("Attach") ) + wxT('\t') + wxT("CTRL+T"), _("Attach selected devices"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_cmd_attach->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("check_svg"), wxT("check_svg_dark")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_cmd_attach->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("check_svg"), wxT("check_svg_dark")), {16, 16} ) );
	#endif
	m_menu_devices->Append( m_cmd_attach );

	m_menu_devices->AppendSeparator();

	wxMenuItem* m_cmd_attach_stop;
	m_cmd_attach_stop = new wxMenuItem( m_menu_devices, ID_ATTACH_STOP, wxString( _("Stop") ) + wxT('\t') + wxT("ALT+T"), _("Stop attach attempts to selected devices"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_cmd_attach_stop->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("attach_stop_svg"), wxT("attach_stop_svg_dark")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_cmd_attach_stop->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("attach_stop_svg"), wxT("attach_stop_svg_dark")), {16, 16} ) );
	#endif
	m_menu_devices->Append( m_cmd_attach_stop );

	wxMenuItem* m_cmd_attach_stop_all;
	m_cmd_attach_stop_all = new wxMenuItem( m_menu_devices, ID_ATTACH_STOP_ALL, wxString( _("Stop All") ) , _("Stop all active attach attempts"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_cmd_attach_stop_all->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("attach_stop_all_svg"), wxT("attach_stop_all_svg_dark")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_cmd_attach_stop_all->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("attach_stop_all_svg"), wxT("attach_stop_all_svg_dark")), {16, 16} ) );
	#endif
	m_menu_devices->Append( m_cmd_attach_stop_all );

	m_menu_devices->AppendSeparator();

	wxMenuItem* m_cmd_detach;
	m_cmd_detach = new wxMenuItem( m_menu_devices, wxID_CLOSE, wxString( _("Detach") ) + wxT('\t') + wxT("CTRL+D"), _("Detach selected devices"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_cmd_detach->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("close_svg"), wxT("close_svg_dark")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_cmd_detach->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("close_svg"), wxT("close_svg_dark")), {16, 16} ) );
	#endif
	m_menu_devices->Append( m_cmd_detach );

	wxMenuItem* m_cmd_detach_all;
	m_cmd_detach_all = new wxMenuItem( m_menu_devices, wxID_CLOSE_ALL, wxString( _("Detach &All") ) + wxT('\t') + wxT("CTRL+X"), _("Detach all devices"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_cmd_detach_all->SetBitmaps( wxBitmapBundle::FromSVGResource( wxT("dismiss_svg"), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_cmd_detach_all->SetBitmap( wxBitmapBundle::FromSVGResource( wxT("dismiss_svg"), {16, 16} ) );
	#endif
	m_menu_devices->Append( m_cmd_detach_all );

	m_menubar->Append( m_menu_devices, _("Devices") );

	m_menu_log = new wxMenu();
	wxMenuItem* m_log_toggle;
	m_log_toggle = new wxMenuItem( m_menu_log, ID_TOGGLE_LOG_WINDOW, wxString( _("Toggle window") ) + wxT('\t') + wxT("CTRL+W"), _("Show/hide the window with log records"), wxITEM_CHECK );
	#ifdef __WXMSW__
	m_log_toggle->SetBitmaps( wxNullBitmap );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_log_toggle->SetBitmap( wxNullBitmap );
	#endif
	m_menu_log->Append( m_log_toggle );

	wxMenuItem* m_log_verbose;
	m_log_verbose = new wxMenuItem( m_menu_log, wxID_ANY, wxString( _("Verbose") ) , _("Show debug messages in the log window"), wxITEM_CHECK );
	#ifdef __WXMSW__
	m_log_verbose->SetBitmaps( wxNullBitmap );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_log_verbose->SetBitmap( wxNullBitmap );
	#endif
	m_menu_log->Append( m_log_verbose );

	wxMenuItem* m_log_library;
	m_log_library = new wxMenuItem( m_menu_log, wxID_ANY, wxString( _("Library") ) , _("Show debug messages from libusbip"), wxITEM_CHECK );
	#ifdef __WXMSW__
	m_log_library->SetBitmaps( wxNullBitmap );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_log_library->SetBitmap( wxNullBitmap );
	#endif
	m_menu_log->Append( m_log_library );

	m_menubar->Append( m_menu_log, _("Log") );

	m_menu_help = new wxMenu();
	wxMenuItem* m_help_about;
	m_help_about = new wxMenuItem( m_menu_help, wxID_ABOUT, wxString( _("About") ) , wxEmptyString, wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_help_about->SetBitmaps( wxBitmapBundle::FromSVGResource( pick_resname(wxT("info_svg"), wxT("info_svg_dark")), {16, 16} ) );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_help_about->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("info_svg"), wxT("info_svg_dark")), {16, 16} ) );
	#endif
	m_menu_help->Append( m_help_about );

	wxMenuItem* m_help_about_lib;
	m_help_about_lib = new wxMenuItem( m_menu_help, wxID_ANY, wxString( _("wxWidgets") ) , _("Show information about the library"), wxITEM_NORMAL );
	#ifdef __WXMSW__
	m_help_about_lib->SetBitmaps( wxNullBitmap );
	#elif (defined( __WXGTK__ ) || defined( __WXOSX__ ))
	m_help_about_lib->SetBitmap( wxNullBitmap );
	#endif
	m_menu_help->Append( m_help_about_lib );

	m_menubar->Append( m_menu_help, _("Help") );

	this->SetMenuBar( m_menubar );

	m_auiToolBar = new wxAuiToolBar( this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxAUI_TB_DEFAULT_STYLE|wxAUI_TB_GRIPPER|wxAUI_TB_TEXT );
	m_auiToolBar->SetToolSeparation( 1 );
	m_tool_reload = m_auiToolBar->AddTool( wxID_REFRESH, _("Reload"), wxBitmapBundle::FromSVGResource( pick_resname(wxT("refresh_svg"), wxT("refresh_svg_dark")), {24, 24} ), wxNullBitmap, wxITEM_NORMAL, _("Show attached devices"), wxEmptyString, NULL );

	m_auiToolBar->AddSeparator();

	m_tool_attach = m_auiToolBar->AddTool( wxID_ANY, _("Attach"), wxBitmapBundle::FromSVGResource( pick_resname(wxT("check_svg"), wxT("check_svg_dark")), {24, 24} ), wxNullBitmap, wxITEM_NORMAL, _("Attach selected devices"), wxEmptyString, NULL );

	m_tool_attach_stop = m_auiToolBar->AddTool( wxID_ANY, _("Stop"), wxBitmapBundle::FromSVGResource( pick_resname(wxT("attach_stop_svg"), wxT("attach_stop_svg_dark")), {24, 24} ), wxNullBitmap, wxITEM_NORMAL, _("Stop attach attempts to selected devices"), wxEmptyString, NULL );

	m_tool_attach_stop_all = m_auiToolBar->AddTool( wxID_ANY, _("Stop All"), wxBitmapBundle::FromSVGResource( pick_resname(wxT("attach_stop_all_svg"), wxT("attach_stop_all_svg_dark")), {24, 24} ), wxNullBitmap, wxITEM_NORMAL, _("Stop all active attach attempts"), wxEmptyString, NULL );

	m_auiToolBar->AddSeparator();

	m_tool_detach = m_auiToolBar->AddTool( wxID_ANY, _("Detach"), wxBitmapBundle::FromSVGResource( pick_resname(wxT("close_svg"), wxT("close_svg_dark")), {24, 24} ), wxNullBitmap, wxITEM_NORMAL, _("Detach selected devices"), wxEmptyString, NULL );

	m_tool_detach_all = m_auiToolBar->AddTool( wxID_ANY, _("Detach All"), wxBitmapBundle::FromSVGResource( wxT("dismiss_svg"), {24, 24} ), wxNullBitmap, wxITEM_NORMAL, _("Detach all devices"), wxEmptyString, NULL );

	m_auiToolBar->AddSeparator();

	m_tool_load = m_auiToolBar->AddTool( wxID_ANY, _("Load"), wxBitmapBundle::FromSVGResource( pick_resname(wxT("save_alt_svg"), wxT("save_alt_svg_dark")), {24, 24} ), wxNullBitmap, wxITEM_NORMAL, _("Load saved devices"), wxEmptyString, NULL );

	m_tool_save = m_auiToolBar->AddTool( wxID_SAVE, _("Save"), wxBitmapBundle::FromSVGResource( pick_resname(wxT("save_svg"), wxT("save_svg_dark")), {24, 24} ), wxNullBitmap, wxITEM_NORMAL, _("Save devices"), wxEmptyString, NULL );

	m_auiToolBar->Realize();
	m_mgr.AddPane( m_auiToolBar, wxAuiPaneInfo() .Top() .CaptionVisible( false ).CloseButton( false ).Gripper().Dock().Resizable().FloatingSize( wxSize( -1,-1 ) ).Floatable( false ).Layer( 10 ).ToolbarPane() );

	m_auiToolBarAdd = new wxAuiToolBar( this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxAUI_TB_DEFAULT_STYLE|wxAUI_TB_GRIPPER|wxTAB_TRAVERSAL );
	m_auiToolBarAdd->SetToolSeparation( 1 );
	m_staticTextServer = new wxStaticText( m_auiToolBarAdd, wxID_ANY, _("Server"), wxDefaultPosition, wxDefaultSize, wxALIGN_CENTER_HORIZONTAL );
	m_staticTextServer->Wrap( -1 );
	m_staticTextServer->SetToolTip( _("USBIP server hostname or IP address") );

	m_auiToolBarAdd->AddControl( m_staticTextServer );
	m_comboBoxServer = new wxComboBox( m_auiToolBarAdd, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, 0, NULL, wxCB_DROPDOWN|wxCB_SORT );
	m_comboBoxServer->SetToolTip( _("Hostname or IP address") );

	m_auiToolBarAdd->AddControl( m_comboBoxServer );
	m_staticTextPort = new wxStaticText( m_auiToolBarAdd, wxID_ANY, _("Port"), wxDefaultPosition, wxDefaultSize, wxALIGN_CENTER_HORIZONTAL );
	m_staticTextPort->Wrap( -1 );
	m_staticTextPort->SetToolTip( _("TCP/IP port number") );

	m_auiToolBarAdd->AddControl( m_staticTextPort );
	m_spinCtrlPort = new wxSpinCtrl( m_auiToolBarAdd, wxID_ANY, wxEmptyString, wxDefaultPosition, wxDefaultSize, wxALIGN_RIGHT|wxSP_ARROW_KEYS|wxSP_WRAP, 1025, 65535, 0 );
	m_spinCtrlPort->SetToolTip( _("TCP/IP port number") );

	m_auiToolBarAdd->AddControl( m_spinCtrlPort );
	m_button_add = new wxButton( m_auiToolBarAdd, wxID_ADD, _("Add devices"), wxDefaultPosition, wxDefaultSize, 0 );

	m_button_add->SetDefault();

	m_button_add->SetBitmap( wxBitmapBundle::FromSVGResource( pick_resname(wxT("add_svg"), wxT("add_svg_dark")), {24, 24} ) );
	m_auiToolBarAdd->AddControl( m_button_add );
	m_auiToolBarAdd->Realize();
	m_mgr.AddPane( m_auiToolBarAdd, wxAuiPaneInfo() .Top() .CaptionVisible( false ).CloseButton( false ).Gripper().Dock().Resizable().FloatingSize( wxSize( 137,137 ) ).Floatable( false ).Layer( 10 ).ToolbarPane() );

	m_treeListCtrl = new wxTreeListCtrl( this, wxID_ANY, wxDefaultPosition, wxDefaultSize, wxTL_MULTIPLE );
	m_treeListCtrl->SetFont( wxFont( wxNORMAL_FONT->GetPointSize(), wxFONTFAMILY_DEFAULT, wxFONTSTYLE_NORMAL, wxFONTWEIGHT_NORMAL, false, wxEmptyString ) );
	m_treeListCtrl->SetBackgroundColour( wxSystemSettings::GetColour( wxSYS_COLOUR_WINDOW ) );

	m_mgr.AddPane( m_treeListCtrl, wxAuiPaneInfo() .Center() .Caption( _("USB devices") ).CloseButton( false ).PaneBorder( false ).Movable( false ).Dock().Resizable().FloatingSize( wxDefaultSize ).DockFixed( true ).BottomDockable( false ).TopDockable( false ).LeftDockable( false ).RightDockable( false ).Floatable( false ) );

	m_treeListCtrl->AppendColumn( _("Server / Bus-Id"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_LEFT, wxCOL_REORDERABLE|wxCOL_RESIZABLE|wxCOL_SORTABLE );
	m_treeListCtrl->AppendColumn( _("Port"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_CENTER, wxCOL_REORDERABLE|wxCOL_RESIZABLE|wxCOL_SORTABLE );
	m_treeListCtrl->AppendColumn( _("Speed"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_LEFT, wxCOL_REORDERABLE|wxCOL_RESIZABLE|wxCOL_SORTABLE );
	m_treeListCtrl->AppendColumn( _("Vendor"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_LEFT, wxCOL_REORDERABLE|wxCOL_RESIZABLE|wxCOL_SORTABLE );
	m_treeListCtrl->AppendColumn( _("Product"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_LEFT, wxCOL_REORDERABLE|wxCOL_RESIZABLE|wxCOL_SORTABLE );
	m_treeListCtrl->AppendColumn( _("State"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_CENTER, wxCOL_REORDERABLE|wxCOL_RESIZABLE|wxCOL_SORTABLE );
	m_treeListCtrl->AppendColumn( _("Auto"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_CENTER, wxCOL_REORDERABLE|wxCOL_RESIZABLE|wxCOL_SORTABLE );
	m_treeListCtrl->AppendColumn( _("Reconnect"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_CENTER, wxCOL_REORDERABLE|wxCOL_RESIZABLE|wxCOL_SORTABLE );
	m_treeListCtrl->AppendColumn( _("Notes"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_LEFT, wxCOL_REORDERABLE|wxCOL_RESIZABLE|wxCOL_SORTABLE );
	m_treeListCtrl->AppendColumn( _("DeviceId"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_CENTER, wxCOL_HIDDEN|wxCOL_REORDERABLE|wxCOL_RESIZABLE|wxCOL_SORTABLE );
	m_treeListCtrl->AppendColumn( _("Serial Number"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_LEFT, wxCOL_REORDERABLE|wxCOL_RESIZABLE|wxCOL_SORTABLE );
	m_treeListCtrl->AppendColumn( _("Receive Mode"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_LEFT, wxCOL_REORDERABLE|wxCOL_RESIZABLE|wxCOL_SORTABLE );
	m_treeListCtrl->AppendColumn( _("Isolation"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_LEFT, wxCOL_REORDERABLE|wxCOL_RESIZABLE|wxCOL_SORTABLE );
	m_treeListCtrl->AppendColumn( _("SourceId"), wxCOL_WIDTH_AUTOSIZE, wxALIGN_CENTER, wxCOL_HIDDEN );


	m_mgr.Update();
	this->Centre( wxBOTH );

	// Connect Events
	this->Connect( wxEVT_CLOSE_WINDOW, wxCloseEventHandler( Frame::on_close ) );
	this->Connect( wxEVT_MOUSEWHEEL, wxMouseEventHandler( Frame::on_frame_mouse_wheel ) );
	m_menu_file->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_load ), this, m_file_load->GetId());
	m_menu_file->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_save ), this, m_file_save->GetId());
	m_menu_file->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_save_selected ), this, m_file_save_selected->GetId());
	this->Connect( m_file_save_selected->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_selected_devices_update_ui ) );
	m_menu_file->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_start_in_tray ), this, m_file_start_in_tray->GetId());
	this->Connect( m_file_start_in_tray->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_start_in_tray_update_ui ) );
	m_menu_file->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_close_to_tray ), this, m_file_close_to_tray->GetId());
	this->Connect( m_file_close_to_tray->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_close_to_tray_update_ui ) );
	m_menu_file->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_exit ), this, m_file_exit->GetId());
	m_menu_edit->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_select_all ), this, m_select_all->GetId());
	this->Connect( m_select_all->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_devices_update_ui ) );
	m_menu_edit->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_copy_rows ), this, m_copy_rows->GetId());
	this->Connect( m_copy_rows->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_any_selected_devices_update_ui ) );
	m_menu_edit->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_edit_notes ), this, m_edit_notes->GetId());
	this->Connect( m_edit_notes->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_edit_device_update_ui ) );
	m_menu_edit->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_persistent ), this, m_persistent->GetId());
	this->Connect( m_persistent->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_persistent_update_ui ) );
	m_menu_edit->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_reconnect ), this, m_reconnect->GetId());
	this->Connect( m_reconnect->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_reconnect_update_ui ) );
	m_menu_edit->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_receive_mode ), this, m_recv_zero_copy->GetId());
	this->Connect( m_recv_zero_copy->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_receive_mode_update_ui ) );
	m_menu_edit->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_receive_mode ), this, m_recv_low_latency->GetId());
	this->Connect( m_recv_low_latency->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_receive_mode_update_ui ) );
	m_menu_edit->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_isolation ), this, m_isolation_none->GetId());
	this->Connect( m_isolation_none->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_isolation_update_ui ) );
	m_menu_edit->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_isolation ), this, m_isolation_session->GetId());
	this->Connect( m_isolation_session->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_isolation_update_ui ) );
	m_menu_edit->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_isolation ), this, m_isolation_user->GetId());
	this->Connect( m_isolation_user->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_isolation_update_ui ) );
	m_menu_edit->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_edit_serial ), this, m_edit_serial->GetId());
	this->Connect( m_edit_serial->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_edit_device_update_ui ) );
	m_menu_edit->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_edit_gen_serial ), this, m_edit_gen_serial->GetId());
	this->Connect( m_edit_gen_serial->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_edit_device_update_ui ) );
	m_menu_columns->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_column ), this, m_view_busid->GetId());
	this->Connect( m_view_busid->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	m_menu_columns->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_column ), this, m_view_port->GetId());
	this->Connect( m_view_port->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	m_menu_columns->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_column ), this, m_view_speed->GetId());
	this->Connect( m_view_speed->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	m_menu_columns->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_column ), this, m_view_vendor->GetId());
	this->Connect( m_view_vendor->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	m_menu_columns->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_column ), this, m_view_product->GetId());
	this->Connect( m_view_product->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	m_menu_columns->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_column ), this, m_view_state->GetId());
	this->Connect( m_view_state->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	m_menu_columns->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_column ), this, m_view_persistent->GetId());
	this->Connect( m_view_persistent->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	m_menu_columns->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_column ), this, m_view_reconnect->GetId());
	this->Connect( m_view_reconnect->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	m_menu_columns->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_column ), this, m_view_notes->GetId());
	this->Connect( m_view_notes->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	m_menu_columns->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_column ), this, m_view_devid->GetId());
	this->Connect( m_view_devid->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	m_menu_columns->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_column ), this, m_view_serial->GetId());
	this->Connect( m_view_serial->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	m_menu_columns->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_column ), this, m_view_receive_mode->GetId());
	this->Connect( m_view_receive_mode->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	m_menu_columns->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_column ), this, m_view_isolation->GetId());
	this->Connect( m_view_isolation->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	m_view_appearance->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_appearance ), this, m_appearance_system->GetId());
	m_view_appearance->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_appearance ), this, m_appearance_light->GetId());
	m_view_appearance->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_appearance ), this, m_appearance_dark->GetId());
	m_menu_view->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_zebra ), this, m_view_zebra->GetId());
	this->Connect( m_view_zebra->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_zebra_update_ui ) );
	m_menu_view->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_labels ), this, m_view_labels->GetId());
	this->Connect( m_view_labels->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_labels_update_ui ) );
	m_menu_view->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_font_increase ), this, m_view_font_increase->GetId());
	m_menu_view->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_font_decrease ), this, m_view_font_decrease->GetId());
	m_menu_view->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_font_default ), this, m_view_font_default->GetId());
	m_menu_view->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_view_reset ), this, m_view_reset->GetId());
	m_menu_devices->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_reload ), this, m_cmd_reload->GetId());
	m_menu_devices->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::add_exported_devices ), this, m_cmd_add->GetId());
	m_menu_devices->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_attach ), this, m_cmd_attach->GetId());
	this->Connect( m_cmd_attach->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_any_selected_devices_update_ui ) );
	m_menu_devices->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_attach_stop ), this, m_cmd_attach_stop->GetId());
	this->Connect( m_cmd_attach_stop->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_any_selected_devices_update_ui ) );
	m_menu_devices->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_attach_stop_all ), this, m_cmd_attach_stop_all->GetId());
	m_menu_devices->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_detach ), this, m_cmd_detach->GetId());
	this->Connect( m_cmd_detach->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_selected_devices_update_ui ) );
	m_menu_devices->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_detach_all ), this, m_cmd_detach_all->GetId());
	m_menu_log->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_log_show ), this, m_log_toggle->GetId());
	this->Connect( m_log_toggle->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_log_show_update_ui ) );
	m_menu_log->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_log_verbose ), this, m_log_verbose->GetId());
	this->Connect( m_log_verbose->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_log_verbose_update_ui ) );
	m_menu_log->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_log_library ), this, m_log_library->GetId());
	this->Connect( m_log_library->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_log_library_update_ui ) );
	m_menu_help->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_help_about ), this, m_help_about->GetId());
	m_menu_help->Bind(wxEVT_COMMAND_MENU_SELECTED, wxCommandEventHandler( Frame::on_help_about_lib ), this, m_help_about_lib->GetId());
	m_auiToolBar->Connect( wxEVT_MOUSEWHEEL, wxMouseEventHandler( Frame::on_frame_mouse_wheel ), NULL, this );
	this->Connect( m_tool_reload->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_reload ) );
	this->Connect( m_tool_attach->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_attach ) );
	this->Connect( m_tool_attach->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_any_selected_devices_update_ui ) );
	this->Connect( m_tool_attach_stop->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_attach_stop ) );
	this->Connect( m_tool_attach_stop->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_any_selected_devices_update_ui ) );
	this->Connect( m_tool_attach_stop_all->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_attach_stop_all ) );
	this->Connect( m_tool_detach->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_detach ) );
	this->Connect( m_tool_detach->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_selected_devices_update_ui ) );
	this->Connect( m_tool_detach_all->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_detach_all ) );
	this->Connect( m_tool_load->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_load ) );
	this->Connect( m_tool_save->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_save ) );
	m_auiToolBarAdd->Connect( wxEVT_MOUSEWHEEL, wxMouseEventHandler( Frame::on_frame_mouse_wheel ), NULL, this );
	m_button_add->Connect( wxEVT_COMMAND_BUTTON_CLICKED, wxCommandEventHandler( Frame::add_exported_devices ), NULL, this );
	m_treeListCtrl->Connect( wxEVT_TREELIST_ITEM_ACTIVATED, wxTreeListEventHandler( Frame::on_item_activated ), NULL, this );
	m_treeListCtrl->Connect( wxEVT_TREELIST_ITEM_CONTEXT_MENU, wxTreeListEventHandler( Frame::on_item_context_menu ), NULL, this );
}

Frame::~Frame()
{
	// Disconnect Events
	this->Disconnect( wxEVT_CLOSE_WINDOW, wxCloseEventHandler( Frame::on_close ) );
	this->Disconnect( wxEVT_MOUSEWHEEL, wxMouseEventHandler( Frame::on_frame_mouse_wheel ) );
	this->Disconnect( wxID_SAVEAS, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_selected_devices_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_start_in_tray_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_close_to_tray_update_ui ) );
	this->Disconnect( wxID_SELECTALL, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_devices_update_ui ) );
	this->Disconnect( wxID_COPY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_any_selected_devices_update_ui ) );
	this->Disconnect( ID_EDIT_NOTES, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_edit_device_update_ui ) );
	this->Disconnect( ID_PERSISTENT, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_persistent_update_ui ) );
	this->Disconnect( ID_RECONNECT, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_reconnect_update_ui ) );
	this->Disconnect( ID_RECV_ZERO_COPY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_receive_mode_update_ui ) );
	this->Disconnect( ID_RECV_LOW_LATENCY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_receive_mode_update_ui ) );
	this->Disconnect( ID_ISOLATION_NONE, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_isolation_update_ui ) );
	this->Disconnect( ID_ISOLATION_SESSION, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_isolation_update_ui ) );
	this->Disconnect( ID_ISOLATION_USER, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_isolation_update_ui ) );
	this->Disconnect( ID_EDIT_SERIAL, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_edit_device_update_ui ) );
	this->Disconnect( ID_EDIT_GEN_SERIAL, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_edit_device_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_column_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_zebra_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_view_labels_update_ui ) );
	this->Disconnect( ID_ATTACH, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_any_selected_devices_update_ui ) );
	this->Disconnect( ID_ATTACH_STOP, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_any_selected_devices_update_ui ) );
	this->Disconnect( wxID_CLOSE, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_selected_devices_update_ui ) );
	this->Disconnect( ID_TOGGLE_LOG_WINDOW, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_log_show_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_log_verbose_update_ui ) );
	this->Disconnect( wxID_ANY, wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_log_library_update_ui ) );
	m_auiToolBar->Disconnect( wxEVT_MOUSEWHEEL, wxMouseEventHandler( Frame::on_frame_mouse_wheel ), NULL, this );
	this->Disconnect( m_tool_reload->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_reload ) );
	this->Disconnect( m_tool_attach->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_attach ) );
	this->Disconnect( m_tool_attach->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_any_selected_devices_update_ui ) );
	this->Disconnect( m_tool_attach_stop->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_attach_stop ) );
	this->Disconnect( m_tool_attach_stop->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_any_selected_devices_update_ui ) );
	this->Disconnect( m_tool_attach_stop_all->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_attach_stop_all ) );
	this->Disconnect( m_tool_detach->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_detach ) );
	this->Disconnect( m_tool_detach->GetId(), wxEVT_UPDATE_UI, wxUpdateUIEventHandler( Frame::on_has_selected_devices_update_ui ) );
	this->Disconnect( m_tool_detach_all->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_detach_all ) );
	this->Disconnect( m_tool_load->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_load ) );
	this->Disconnect( m_tool_save->GetId(), wxEVT_COMMAND_TOOL_CLICKED, wxCommandEventHandler( Frame::on_save ) );
	m_auiToolBarAdd->Disconnect( wxEVT_MOUSEWHEEL, wxMouseEventHandler( Frame::on_frame_mouse_wheel ), NULL, this );
	m_button_add->Disconnect( wxEVT_COMMAND_BUTTON_CLICKED, wxCommandEventHandler( Frame::add_exported_devices ), NULL, this );
	m_treeListCtrl->Disconnect( wxEVT_TREELIST_ITEM_ACTIVATED, wxTreeListEventHandler( Frame::on_item_activated ), NULL, this );
	m_treeListCtrl->Disconnect( wxEVT_TREELIST_ITEM_CONTEXT_MENU, wxTreeListEventHandler( Frame::on_item_context_menu ), NULL, this );

	m_mgr.UnInit();

}
