#pragma once
#include "stdafx.h"
#include <memory>
#include "artist_info_view.h"
#include <mutex>
#include <string>
#include <vector>
#include "../include/musicbrainz_db_types.h"
#include "activity_webview.h"
#include "listenbrainz_similar_artists.h"
#include "artist_search.h"

// Result of a background "list artists" request, polled by the window's timer.
struct activity_reload_state {
    std::mutex m;
    bool ready = false;
    uint64_t revision = 0;
    std::vector<artist_list_item> rows;
};

// Result of a background lookup of the playing artist's stored record.
// Web addresses of the playing artist taken from its MusicBrainz URL relations
// (empty when the artist has none of that kind).
struct np_links {
    std::wstring lastfm, allmusic, discogs, official;
};

struct activity_np_fetch {
    std::mutex m;
    bool ready = false;
    bool ok = false;
    artist_record record;
    np_links links;
    std::shared_ptr<const mbdb_info_content> content; // built on the background thread
};

// Result of a ListenBrainz request; the worker only writes under the mutex and
// the window timer installs the result on the UI thread.
struct activity_similar_artists_state {
    std::mutex m;
    bool ready = false;
    bool ok = false;
    std::string artist_mbid;
    std::string error;
    std::vector<listenbrainz_similar_artist> artists;
};

// What the panel needs from its host (DUI element or CUI panel).
class activity_host {
public:
    virtual ~activity_host() {}
    // Fill in the host's current background/text colours.
    virtual bool query_colours(COLORREF& background, COLORREF& text) = 0;
    // The host's preferred font, or nullptr for the default GUI font. Not owned.
    virtual HFONT query_font() = 0;
    // True while the host is in layout edit mode (Default UI). In that mode the
    // panel must not take mouse input so the host can select and move it.
    virtual bool is_edit_mode() { return false; }
    // The host's highlight colour (Default UI: the "highlight" colour of the colour scheme),
    // used for hyperlinks. Return false when the host has none; a built-in colour is used.
    virtual bool query_highlight_colour(COLORREF& highlight) { (void)highlight; return false; }
};

// Owner-drawn panel showing database statistics and a live event feed. Used by
// both the Default UI element and the Columns UI panel.
//
// Theming: colours come from the host and the window re-reads them on every
// refresh_theme() call (host colour/font notifications) and on its 250 ms timer,
// so switching between light and dark schemes is picked up either way. Dark mode
// is detected from the background luminance and selects readable status colours.
class activity_window : public CWindowImpl<activity_window> {
public:
    DECLARE_WND_CLASS_EX(NULL, CS_DBLCLKS, 0)

    void set_host(activity_host* host) { m_host = host; }
    void refresh_theme(); // call when the host reports colour/font changes
    void on_edit_mode_changed(); // call when the host's layout edit mode is toggled
    void show_now_playing_only(); // standalone "Now playing" panel: only that view, no title/tabs
    void show_selected_only();    // standalone "Selected Artist" panel: only that view, no title/tabs

    BEGIN_MSG_MAP(activity_window)
        MESSAGE_HANDLER(WM_CREATE, OnCreate)
        MESSAGE_HANDLER(WM_DESTROY, OnDestroy)
        MESSAGE_HANDLER(WM_TIMER, OnTimer)
        MESSAGE_HANDLER(WM_PAINT, OnPaint)
        MESSAGE_HANDLER(WM_ERASEBKGND, OnEraseBkgnd)
        MESSAGE_HANDLER(WM_SIZE, OnSize)
        MESSAGE_HANDLER(WM_MOUSEWHEEL, OnMouseWheel)
        MESSAGE_HANDLER(WM_MOUSEMOVE, OnMouseMove)
        MESSAGE_HANDLER(WM_KEYDOWN, OnKeyDown)
        MESSAGE_HANDLER(WM_COMMAND, OnCommand)
        MESSAGE_HANDLER(WM_CTLCOLOREDIT, OnCtlColorEdit)
        MESSAGE_HANDLER(WM_GETDLGCODE, OnGetDlgCode)
        MESSAGE_HANDLER(WM_SETFOCUS, OnFocusChange)
        MESSAGE_HANDLER(WM_KILLFOCUS, OnFocusChange)
        MESSAGE_HANDLER(WM_MOUSELEAVE, OnMouseLeave)
        MESSAGE_HANDLER(WM_LBUTTONDOWN, OnLButtonDown)
        MESSAGE_HANDLER(WM_LBUTTONUP, OnLButtonUp)
        MESSAGE_HANDLER(WM_CAPTURECHANGED, OnCaptureChanged)
        MESSAGE_HANDLER(WM_LBUTTONDBLCLK, OnLButtonDblClk)
        MESSAGE_HANDLER(WM_NOTIFY, OnNotify)
        MESSAGE_HANDLER(WM_SYSCOLORCHANGE, OnThemeMessage)
        MESSAGE_HANDLER(WM_SETTINGCHANGE, OnThemeMessage)
        MESSAGE_HANDLER(WM_CONTEXTMENU, OnContextMenu)
        MESSAGE_HANDLER(WM_NCHITTEST, OnNcHitTest)
        MESSAGE_HANDLER(WM_SETCURSOR, OnSetCursor)
    END_MSG_MAP()

private:
    LRESULT OnCreate(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnDestroy(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnTimer(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnPaint(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnEraseBkgnd(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnSize(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnMouseWheel(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnMouseMove(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnKeyDown(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnCommand(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnCtlColorEdit(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnGetDlgCode(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnFocusChange(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnMouseLeave(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnLButtonDown(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnLButtonUp(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnCaptureChanged(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnSetCursor(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnLButtonDblClk(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnNotify(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnThemeMessage(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnContextMenu(UINT, WPARAM, LPARAM, BOOL&);
    LRESULT OnNcHitTest(UINT, WPARAM, LPARAM, BOOL&);

    bool update_theme(); // returns true if anything changed
    void paint(HDC dc, const RECT& rc);
    void copy_events();
    int hit_test(POINT pt) const;     // index into m_btn, or -1
    bool button_enabled(int index) const;
    void activate_button(int index);

    // Artists tab (activity_artists.cpp)
    void paint_tabs(HDC dc, int x, int right, int& y, int line_h, int gap, int dpi, long long db_artists);
    void paint_artists(HDC dc, const RECT& rc, int x, int right, int& y, int line_h, int gap, int pad, int dpi);
    void draw_button(HDC dc, int index, const std::wstring& label);
    void draw_thin_thumb(HDC dc, const RECT& slot, bool active, int dpi) const;
    void draw_flat_button(HDC dc, const RECT& r, const std::wstring& label, bool enabled, bool hot, bool down);
    void paint_search_box(HDC dc, const RECT& frame, int dpi); // rounded frame, clear button, positions the edit
    bool tab_mouse_down(POINT pt);
    bool artists_mouse_down(POINT pt);
    // Scrollbar beside the events list / artists table (activity_scrollbar.cpp)
    void draw_scrollbar(HDC dc, int left, int top, int bottom, int dpi, size_t total, size_t visible, size_t offset,
                        const RECT* hover_area = nullptr); // the thumb only shows while the pointer is in hover_area
    bool scrollbar_mouse_down(POINT pt);
    void scrollbar_mouse_move(POINT pt);
    void scrollbar_mouse_up();
    size_t scroll_max() const;
    void set_scroll(long long offset);

    // Now-playing tab (activity_nowplaying.cpp)
    bool splitter_mouse_down(POINT pt);
    void splitter_mouse_move(POINT pt);
    void splitter_mouse_up();
    void paint_nowplaying(HDC dc, const RECT& rc, int x, int right, int& y, int line_h, int gap, int pad, int dpi);
    bool poll_nowplaying();
    bool picker_mouse_down(POINT pt);            // click in the compact artist list of the Selected Artist tab
    void adopt_table_focus();                    // pick the Artists table's focused artist when it changed
    bool poll_selected_artist();                 // "Selected Artist" tab: follows the Artists table's focused row
    void start_np_fetch(const std::string& mbid); // loads and formats an artist record off the UI thread
    void reset_info_source();                    // the Now playing / Selected Artist view switched its data source
    bool picker_shown() const; // Selected Artist tab with its search box + artist list visible
    bool np_view() const { return m_view == 2 || m_view == 3; } // views that show the artist text + browser
    void render_nowplaying();
    void show_auto_open_menu(); // the drop-down that picks the page opened automatically
    bool resolve_auto_page(unsigned source, std::wstring& url) const;
    void create_info();
    void position_info(const RECT& r);

    bool artists_dbl_click(POINT pt);     // opens the artist info window
    void artists_wheel(int steps);
    void artists_context_menu(POINT screen_pt);
    // Artists table header: resize, reorder, sort, layout memory
    int header_border_at(POINT pt) const;           // display position whose right border is at pt, or -1
    int header_cell_at(POINT pt) const;             // display position of the cell at pt, or -1
    bool header_mouse_down(POINT pt);
    void header_mouse_move(POINT pt);
    void header_mouse_up(POINT pt);
    void header_cancel();
    void reset_table_layout();
    void load_table_layout();
    void save_table_layout() const;
    int table_dpi() const;
    void similar_context_menu(POINT screen_pt);
    void export_similar_list();
    void reload_artists();   // asks the background thread for a fresh list
    bool poll_reload();      // installs a finished list; true if anything changed
    void request_similar_artists();
    std::vector<std::string> similar_missing_mbids() const; // similar artists not yet in the database
    void download_similar_artists();
    void download_similar_of_selected();
    bool poll_similar_artists();
    void paint_similar_artists(HDC dc, const RECT& pane, int line_h, int gap, int dpi);
    void create_search();
    void position_search(const RECT& inner);
    void rebuild_haystack();
    void sort_artists();
    void select_range(long long a, long long b, bool clear_first);
    void ensure_visible(long long pos);
    size_t selected_count() const;
    std::vector<std::string> selected_mbids() const; // in display order
    void delete_selected();
    void export_json(bool list_only);
    void copy_mbids();

    activity_host* m_host = nullptr;
    COLORREF m_bg = CLR_INVALID, m_fg = CLR_INVALID;
    COLORREF m_link = CLR_INVALID;          // hyperlink colour from the host, CLR_INVALID = built-in
    COLORREF m_dim = 0, m_accent = 0, m_good = 0, m_warn = 0, m_error = 0;
    bool m_dark = false;
    HFONT m_font = nullptr;  // not owned
    HFONT m_bold = nullptr;  // owned
    uint64_t m_version = 0;
    unsigned m_ticks = 0;
    unsigned long long m_db_size = 0;
    size_t m_scroll = 0, m_max_scroll = 0;
    int m_wheel = 0;
    // Toolbar buttons drawn on the title row: 0 = Search selected, 1 = Cancel queued.
    // Toolbar buttons: 0 = Search selected, 1 = Cancel queued (title row);
    // 2 = Delete selected, 3 = Export JSON, 4 = Refresh (artists tab only).
    // 6 = Download similar artists (similar pane of the artists tab).
    // 7 = Download similar artists of the selected rows (artists toolbar).
    // 8 = Auto-open MusicBrainz page toggle (Now playing tab).
    // 9 = Show/hide artist list toggle (Selected Artist tab).
    RECT m_btn[10] = {};
    int m_hot = -1, m_down = -1;
    RECT m_sb_track = {}, m_sb_thumb = {};   // empty when the list fits
    size_t m_sb_total = 0, m_sb_visible = 0;
    int m_sb_grab = 0;
    bool m_sb_dragging = false, m_sb_hot = false;
    RECT m_sb_hover_rc = {};                // where the pointer must be for the scrollbar thumb to show
    bool m_sb_over = false, m_similar_over = false;
    int m_hot_tab = -1;                     // tab under the pointer
    RECT m_search_clear = {};               // the (x) button of the search box; empty when not shown
    bool m_clear_hot = false;

    // Splitter between the Now playing information and the embedded browser
    RECT m_split_rc = {};                   // grab area between the two columns; empty without a browser
    int m_split_x0 = 0, m_split_w = 0;      // left edge and total width of the two columns
    int m_split_grab = 0;                   // cursor offset from the bar's middle while dragging
    bool m_split_drag = false, m_split_hot = false;

    // Now-playing tab
    CWindow m_info;                         // Rich Edit showing the playing artist
    RECT m_info_applied = {};
    uint64_t m_np_revision = 0, m_np_db_revision = 0;
    int m_np_state = 0;                     // mbdb_activity::np_state_t
    std::string m_np_label, m_np_mbid;
    bool m_np_has_record = false, m_np_raw = false, m_np_dirty = true;
    artist_record m_np_record;
    np_links m_np_links;                    // of m_np_record, for the auto-open drop-down
    std::shared_ptr<const mbdb_info_content> m_np_content; // ready-to-render sections for the record
    std::shared_ptr<activity_np_fetch> m_np_fetch;
    bool m_tracking = false;
    bool m_np_page_blank = false;           // the browser was blanked while looking up / not found
    std::string m_np_page_mbid;             // artist whose page was opened automatically
    unsigned m_np_page_source = 0;          // ...and which page (see mbdb_prefs::auto_page_source)
	activity_webview m_webview;
		
    // Artists tab
    bool m_np_only = false;                 // standalone Now playing panel
    int m_view = 0;                         // 0 = activity, 1 = artists, 2 = now playing, 3 = selected item
    std::string m_sel_mbid;                 // artist currently loaded into the Selected Artist view
    std::string m_pick_mbid;                // artist chosen in the Selected Artist tab's compact list
    std::string m_pick_last_focus;          // table focus last adopted (so a pick is not overwritten)
    RECT m_pick_rc = {};                    // the compact list (empty when not shown)
    size_t m_pscroll = 0, m_pmax_scroll = 0, m_pvisible = 0;
    int m_prow_h = 0;
    bool m_pick_reveal = false;             // scroll the compact list to the picked artist when drawn
    std::vector<artist_list_item> m_rows;
    std::vector<char> m_sel;                // indexed by row id
    std::vector<size_t> m_order;            // display position -> row id
    uint64_t m_rows_revision = 0;
    bool m_rows_loaded = false;
    std::shared_ptr<activity_reload_state> m_reload; // request in flight, if any
    std::vector<mbdb_search::row> m_haystack; // per row: folded name, aliases, ... for the search
    mbdb_search::query m_query;             // the search text, parsed (see artist_search.h)
    std::string m_filter;                   // search text as typed (trimmed)
    CWindow m_search;                       // EDIT control (artists tab)
    RECT m_search_applied = {};
    int m_search_cue = -1;                  // which grey hint text the search box shows (see position_search)
    HBRUSH m_edit_brush = nullptr;
    COLORREF m_edit_bg = 0;
    HFONT m_search_font_applied = nullptr;
    size_t m_ascroll = 0, m_amax_scroll = 0, m_visible_rows = 0;
    int m_sort_col = 0;                     // 0 name, 1 type, 2 country, 3 area, 4 begin, 5 end, 6 mbid
    bool m_sort_asc = true;
    long long m_focus = -1, m_anchor = -1;  // display positions
    RECT m_tab[4] = {}, m_header_rc = {}, m_list_rc = {}, m_similar_rc = {};
    std::shared_ptr<activity_similar_artists_state> m_similar_fetch;
    std::string m_similar_requested_mbid, m_similar_error;
    std::vector<listenbrainz_similar_artist> m_similar_rows;
    bool m_similar_loading = false;
    int m_similar_row_top = 0, m_similar_row_height = 0;
    size_t m_similar_scroll = 0, m_similar_visible_rows = 0, m_similar_max_scroll = 0;
    long long m_similar_selected = -1;
    RECT m_similar_sb_track = {}, m_similar_sb_thumb = {};
    int m_similar_sb_grab = 0;
    bool m_similar_sb_dragging = false;
    int m_col_x[8] = {};                    // left edges of the 7 table columns (by position) + the right edge
    int m_col_order[7] = { 0, 1, 2, 3, 4, 5, 6 }; // display position -> column id
    int m_col_custom_w[7] = {};             // user width per column id in 96-dpi pixels, 0 = automatic
    enum header_drag_t { hd_none, hd_pressed, hd_resize, hd_move };
    header_drag_t m_hdr_drag = hd_none;
    int m_hdr_col = -1;                     // column id being pressed / resized / moved
    int m_hdr_press_x = 0, m_hdr_start_w = 0, m_hdr_drop = -1;
    int m_row_h = 0;
    bool m_batch_was_visible = false; // so the timer repaints once more when the bar hides
	
};
