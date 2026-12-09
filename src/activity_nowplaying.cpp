// The panel's "Now playing" tab: the artist of the playing track, shown with the
// same sections as the artist info window (rendered by artist_info_window.cpp).
#include "activity_window.h"
#include "activity.h"
#include "activity_util.h"
#include "artist_info_view.h"
#include "artist_table.h"
#include "bg_tasks.h"
#include "preferences.h"
#include <shellapi.h>
#include <nlohmann/json.hpp>
#include <memory>
#include <algorithm>

using namespace actutil;

namespace {

// Page names in the order of mbdb_prefs::auto_page_source().
const wchar_t* const k_page_names[5] = { L"MusicBrainz", L"Last.fm", L"AllMusic", L"Discogs", L"Official website" };

// Text of the drop-down button, e.g. "Auto-open: Discogs" followed by a down arrow.
std::wstring auto_open_label(bool enabled, unsigned source) {
    return std::wstring(L"Auto-open: ") + (enabled ? k_page_names[source > 4 ? 0 : source] : L"Off") + L" \u25BE";
}

bool is_web_address(const std::string& s) {
    return s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0;
}

// Percent-encodes UTF-8 text for use in a URL path or query value.
std::wstring url_encode(const std::string& text) {
    static const char* const hex = "0123456789ABCDEF";
    std::wstring out;
    for (unsigned char c : text) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<wchar_t>(c);
        } else {
            out += L'%';
            out += static_cast<wchar_t>(hex[c >> 4]);
            out += static_cast<wchar_t>(hex[c & 15]);
        }
    }
    return out;
}

// Reads the artist's Last.fm, AllMusic, Discogs and official-homepage addresses from the
// "relations" of the stored MusicBrainz record. Relations that have ended are only used when
// there is no current one. Runs on the background thread; never throws.
np_links extract_links(const std::string& raw_json) {
    np_links links;
    try {
        const auto doc = nlohmann::json::parse(raw_json);
        const auto relations = doc.find("relations");
        if (relations == doc.end() || !relations->is_array()) return links;

        struct pick { std::string url; bool ended = true; };
        pick lastfm, allmusic, discogs, official;

        for (const auto& rel : *relations) {
            if (!rel.is_object()) continue;
            const auto type = rel.find("type");
            const auto url = rel.find("url");
            if (type == rel.end() || !type->is_string() || url == rel.end() || !url->is_object()) continue;
            const auto resource = url->find("resource");
            if (resource == url->end() || !resource->is_string()) continue;
            const std::string address = resource->get<std::string>();
            if (!is_web_address(address)) continue;
            const auto ended_it = rel.find("ended");
            const bool ended = ended_it != rel.end() && ended_it->is_boolean() && ended_it->get<bool>();

            pick* target = nullptr;
            const std::string kind = type->get<std::string>();
            if (kind == "last.fm") target = &lastfm;
            else if (kind == "allmusic") target = &allmusic;
            else if (kind == "discogs") target = &discogs;
            else if (kind == "official homepage") target = &official;
            if (!target) continue;
            if (target->url.empty() || (target->ended && !ended)) { target->url = address; target->ended = ended; }
        }
        links.lastfm = widen(lastfm.url);
        links.allmusic = widen(allmusic.url);
        links.discogs = widen(discogs.url);
        links.official = widen(official.url);
    } catch (const std::exception&) {
    }
    return links;
}

} // namespace

// Used by the standalone "Now playing" panels (Default UI element / Columns UI panel).
void activity_window::show_now_playing_only() {
    m_np_only = true;
    m_view = 2;
    m_np_dirty = true;
    if (IsWindow()) Invalidate(FALSE);
}

// Used by the standalone "Selected Artist" panels: the artist list + information view alone.
void activity_window::show_selected_only() {
    m_np_only = true;
    m_view = 3;
    m_np_dirty = true;
    if (IsWindow()) Invalidate(FALSE);
}

void activity_window::create_info() {
    if (m_info.IsWindow()) return;
    m_info.Attach(mbdb_info_create_richedit(m_hWnd)); // null when Rich Edit is unavailable
}

void activity_window::position_info(const RECT& r) {
    if (!m_info.IsWindow()) return;
    const bool editing = m_host && m_host->is_edit_mode(); // never over the host's edit-mode clicks
    if (EqualRect(&r, &m_info_applied) && (editing || m_info.IsWindowVisible())) return;
    m_info_applied = r;
    m_info.SetWindowPos(nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top,
        SWP_NOZORDER | SWP_NOACTIVATE | (editing ? 0 : SWP_SHOWWINDOW));
}

// Loads the stored record of `mbid` and formats it for the information view, off the UI thread.
void activity_window::start_np_fetch(const std::string& mbid) {
    auto fetch = std::make_shared<activity_np_fetch>();
    m_np_fetch = fetch;
    mbdb_run_async([fetch, mbid] {
        artist_record record;
        const bool ok = mbdb_artist_get(mbid, record);

        // Parsing and formatting the record is the slow part: do it here, not on the UI thread.
        std::shared_ptr<const mbdb_info_content> content;
        if (ok) {
            artist_list_item item;
            item.mbid = record.mbid;
            item.name = record.name;
            item.country = record.country;
            item.type = record.type;
            content = mbdb_info_build(item, &record);
        }

        np_links links;
        if (ok) links = extract_links(record.raw_json); // for the auto-open drop-down

        std::lock_guard<std::mutex> lock(fetch->m);
        fetch->record = std::move(record);
        fetch->links = std::move(links);
        fetch->content = std::move(content);
        fetch->ok = ok;
        fetch->ready = true;
    });
}

// The Now playing and Selected Artist views share one information pane, so switching between
// them (or to a tab that uses neither) starts again from an empty state.
void activity_window::reset_info_source() {
    m_np_revision = 0;
    m_sel_mbid.clear();
    m_np_state = mbdb_activity::np_idle;
    m_np_label.clear();
    m_np_mbid.clear();
    m_np_has_record = false;
    m_np_content.reset();
    m_np_links = np_links();
    m_np_fetch.reset();
    m_np_page_mbid.clear();
    m_np_page_blank = false;
    m_np_dirty = true;
}

// When the Selected Artist tab opens, show the artist focused in the Artists table if that focus
// changed since it was last adopted; otherwise keep the artist picked in the compact list.
void activity_window::adopt_table_focus() {
    std::string focus;
    if (m_focus >= 0 && static_cast<size_t>(m_focus) < m_order.size()) {
        const size_t row_id = m_order[static_cast<size_t>(m_focus)];
        if (row_id < m_rows.size()) focus = m_rows[row_id].mbid;
    }
    if (!focus.empty() && focus != m_pick_last_focus) {
        m_pick_mbid = focus;
        m_pick_reveal = true;
    }
    m_pick_last_focus = focus;
}

// A click on a name in the compact list picks that artist.
bool activity_window::picker_shown() const {
    return m_view == 3 && mbdb_prefs::show_artist_picker();
}

bool activity_window::picker_mouse_down(POINT pt) {
    if (!PtInRect(&m_pick_rc, pt) || PtInRect(&m_sb_track, pt) || m_prow_h <= 0) return false;
    const size_t pos = m_pscroll + static_cast<size_t>((pt.y - m_pick_rc.top) / m_prow_h);
    if (pos < m_order.size()) {
        const size_t row_id = m_order[pos];
        if (row_id < m_rows.size()) {
            m_pick_mbid = m_rows[row_id].mbid;
            Invalidate(FALSE);
        }
    }
    return true;
}

// "Selected Artist" tab: the artist picked in the compact list. Every artist in the list is
// already stored, so no lookup is needed.
bool activity_window::poll_selected_artist() {
    const uint64_t db_rev = mbdb_activity::db_revision();
    const bool selection_changed = m_pick_mbid != m_sel_mbid;
    const bool retry = !selection_changed && !m_sel_mbid.empty() && !m_np_has_record && !m_np_fetch &&
        db_rev != m_np_db_revision;
    if (!selection_changed && !retry) return false; // nothing to do: skip the search through the rows

    std::string mbid = m_pick_mbid, name;
    if (!mbid.empty()) {
        bool found = false;
        for (const auto& r : m_rows) {
            if (r.mbid == mbid) { name = r.name; found = true; break; }
        }
        if (!found && m_rows_loaded) { mbid.clear(); m_pick_mbid.clear(); } // e.g. the artist was deleted
    }

    m_sel_mbid = mbid;
    m_np_db_revision = db_rev;
    m_np_mbid = mbid;
    m_np_label = mbid.empty() ? std::string("No artist is selected. Pick one from the list.") : name;
    m_np_state = mbid.empty() ? mbdb_activity::np_idle : mbdb_activity::np_found;
    if (selection_changed) { m_np_has_record = false; m_np_content.reset(); m_np_links = np_links(); }
    m_np_fetch.reset();
    if (!mbid.empty()) start_np_fetch(mbid);
    m_np_dirty = true;
    return true;
}

// Called from the window timer. Follows the playing track (or, on the Selected Artist tab, the
// focused artist) and loads its stored record off the UI thread.
bool activity_window::poll_nowplaying() {
    bool changed = false;
    if (m_view == 3) {
        changed = poll_selected_artist();
    } else {
    const bool state_changed = mbdb_activity::now_playing_revision() != m_np_revision;
    const uint64_t db_rev = mbdb_activity::db_revision();

    // Also retry when the database changed while we are waiting for a record that was missing.
    const bool retry = !state_changed && m_np_state == mbdb_activity::np_found &&
        !m_np_has_record && !m_np_fetch && db_rev != m_np_db_revision;

    if (state_changed || retry) {
        const auto np = mbdb_activity::now_playing();
        m_np_revision = np.revision;
        m_np_db_revision = db_rev;
        m_np_state = np.state;
        m_np_label = np.label;
        m_np_mbid = np.mbid;
        if (state_changed) { m_np_has_record = false; m_np_content.reset(); m_np_links = np_links(); }
        m_np_fetch.reset();

        if (np.state == mbdb_activity::np_found && !np.mbid.empty())
            start_np_fetch(np.mbid);
        m_np_dirty = true;
        changed = true;
    }
    }

    // Optionally open the playing artist's MusicBrainz page in the embedded browser. Only when
    // the artist changes, so the page the user browsed to is not replaced by later updates
    // for the same artist; a stop (or switching the option off) lets the artist load again.
    if (!mbdb_prefs::auto_load_artist_page() || mbdb_prefs::embedded_browser_disabled() ||
        m_np_state == mbdb_activity::np_idle) {
        m_np_page_mbid.clear();
        m_np_page_blank = false;
    } else if (m_np_state == mbdb_activity::np_found && !m_np_mbid.empty() &&
               (m_np_mbid != m_np_page_mbid || mbdb_prefs::auto_page_source() != m_np_page_source)) {
        // Which page to open follows the drop-down. Pages other than MusicBrainz's own are found
        // through the stored record, so wait for it (resolve_auto_page returns false meanwhile).
        const unsigned source = mbdb_prefs::auto_page_source();
        std::wstring url;
        if (resolve_auto_page(source, url)) {
            m_np_page_mbid = m_np_mbid;
            m_np_page_source = source;
            m_np_page_blank = false;
            m_webview.navigate(url);
        }
    } else if ((m_np_state == mbdb_activity::np_searching || m_np_state == mbdb_activity::np_not_found ||
                m_np_state == mbdb_activity::np_stopped) && !m_np_page_blank) {
        // While the artist is being looked up, when none was found, or when playback has
        // stopped, do not leave the previous artist's page showing: show an empty page.
        m_np_page_blank = true;
        m_np_page_mbid.clear(); // so the same artist loads again once it is found
        m_webview.navigate_blank();
    }

    if (m_np_fetch) {
        bool ready = false, ok = false;
        artist_record record;
        std::shared_ptr<const mbdb_info_content> content;
        np_links links;
        {
            std::lock_guard<std::mutex> lock(m_np_fetch->m);
            if (m_np_fetch->ready) {
                ready = true;
                ok = m_np_fetch->ok;
                record = std::move(m_np_fetch->record);
                content = std::move(m_np_fetch->content);
                links = std::move(m_np_fetch->links);
            }
        }
        if (ready) {
            m_np_fetch.reset();
            m_np_has_record = ok && content;
            if (m_np_has_record) {
                m_np_record = std::move(record);
                m_np_content = std::move(content);
                m_np_links = std::move(links);
            }
            m_np_dirty = true;
            changed = true;
        }
    }
    return changed;
}

// The address the browser should open for the shown artist. false = not known yet (the record
// is still loading), so try again on the next timer tick.
bool activity_window::resolve_auto_page(unsigned source, std::wstring& url) const {
    const std::wstring musicbrainz = L"https://musicbrainz.org/artist/" + widen(m_np_mbid);
    url = musicbrainz;
    if (source == 0) return true;

    const bool have_record = m_np_has_record && m_np_record.mbid == m_np_mbid;
    if (!have_record) return !m_np_fetch; // still loading: wait; no record will come: MusicBrainz's page
    const std::string& name = m_np_record.name;

    switch (source) {
    case 1: // Last.fm: the artist's own link, else the address Last.fm builds from the name
        url = !m_np_links.lastfm.empty() ? m_np_links.lastfm
            : name.empty() ? musicbrainz : L"https://www.last.fm/music/" + url_encode(name);
        break;
    case 2: // AllMusic: the artist's link, else a search for the name
        url = !m_np_links.allmusic.empty() ? m_np_links.allmusic
            : name.empty() ? musicbrainz : L"https://www.allmusic.com/search/artists/" + url_encode(name);
        break;
    case 3: // Discogs: the artist's link, else a search for the name
        url = !m_np_links.discogs.empty() ? m_np_links.discogs
            : name.empty() ? musicbrainz : L"https://www.discogs.com/search/?type=artist&q=" + url_encode(name);
        break;
    case 4: // official website, or MusicBrainz's page (which lists the links) if none is known
        if (!m_np_links.official.empty()) url = m_np_links.official;
        break;
    default:
        break;
    }
    return true;
}

// The drop-down on the Now playing toolbar: pick the page that opens automatically, or Off.
void activity_window::show_auto_open_menu() {
    const bool enabled = mbdb_prefs::auto_load_artist_page();
    const unsigned current = mbdb_prefs::auto_page_source();

    HMENU menu = CreatePopupMenu();
    for (unsigned i = 0; i < 5; ++i) {
        UINT flags = MF_STRING;
        if (enabled && i == current) flags |= MF_CHECKED;
        AppendMenuW(menu, flags, 1 + i, k_page_names[i]);
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (!enabled ? MF_CHECKED : 0), 10, L"Off");

    POINT pt = { m_btn[8].left, m_btn[8].bottom };
    ClientToScreen(&pt); // opens just below the button
    const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, 0, m_hWnd, nullptr);
    DestroyMenu(menu);

    if (cmd >= 1 && cmd <= 5) {
        mbdb_prefs::set_auto_page_source(static_cast<unsigned>(cmd - 1));
        mbdb_prefs::set_auto_load_artist_page(true);
        m_np_page_mbid.clear(); // open the chosen page for the artist that is shown now
    } else if (cmd == 10) {
        mbdb_prefs::set_auto_load_artist_page(false);
    } else {
        return; // closed without choosing
    }
    m_np_dirty = true;
    Invalidate(FALSE);
}

void activity_window::render_nowplaying() {
    if (!m_info.IsWindow()) return;

    if (m_np_state == mbdb_activity::np_found && m_np_has_record && m_np_content) {
        mbdb_info_render(m_info, *m_np_content, m_np_raw, m_dark, m_bg, m_fg, m_font, m_link);
        return;
    }

    std::string message;
    switch (m_np_state) {
    case mbdb_activity::np_idle:
        // The Selected Artist tab has nothing to do with playback: never say "Nothing is playing" there.
        if (m_view == 3)
            message = m_np_label;
        else
            message = m_np_label.empty() ? "Nothing is playing." : m_np_label;
        break;
    case mbdb_activity::np_stopped:
        break; // blank: the first row says "Now Playing : Stopped"
    case mbdb_activity::np_searching:
        message = "Looking up the artist of " + m_np_label + "...";
        break;
    case mbdb_activity::np_not_found:
        message = m_np_label;
        break;
    case mbdb_activity::np_found:
        message = m_np_fetch ? "Loading the stored artist record..."
                             : "There is no stored record for this artist.";
        break;
    }
    mbdb_info_render_message(m_info, message, m_dark, m_bg, m_fg, m_font, m_link);
}

// Link clicks inside the Rich Edit arrive as WM_NOTIFY to the panel.
LRESULT activity_window::OnNotify(
    UINT,
    WPARAM,
    LPARAM lp,
    BOOL& handled
) {
    auto* hdr = reinterpret_cast<LPNMHDR>(lp);

    if (hdr &&
        m_info.IsWindow() &&
        hdr->hwndFrom == m_info.m_hWnd &&
        hdr->code == EN_LINK) {

        const std::wstring url = mbdb_info_get_link(hdr);

        if (!url.empty()) {
            if (mbdb_prefs::embedded_browser_disabled()) {
                // No embedded browser: hand web links to the default one.
                if (url.rfind(L"http://", 0) == 0 || url.rfind(L"https://", 0) == 0)
                    ::ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            } else {
                m_webview.navigate(url);
            }
        }

        return 0;
    }

    handled = FALSE;
    return 0;
}

void activity_window::paint_nowplaying(HDC dc, const RECT& rc, int x, int right, int& y, int line_h,
                                       int gap, int pad, int dpi) {
    (void)gap;
    const int row_gap = MulDiv(4, dpi, 96);

    // Two columns: the status, buttons and information text on the left, and the browser on
    // the right using the full height of the tab (it starts at the top, level with the status).
    const int top = y;
    const int available_width = (std::max)(0, right - x);
    const int np_gap = MulDiv(10, dpi, 96); // also the grab area of the splitter
    const bool use_browser = !mbdb_prefs::embedded_browser_disabled();
    if (use_browser && !m_webview.exists())
        m_webview.create(m_hWnd); // the option was switched off after the panel was created
    // Without the embedded browser the information text uses the whole width.
    // The width of the information column follows the splitter (30% until it is dragged).
    int split = available_width;
    if (use_browser) {
        split = static_cast<int>(static_cast<long long>(available_width) * mbdb_prefs::now_playing_split() / 1000);
        const int min_left = MulDiv(120, dpi, 96), min_right = MulDiv(160, dpi, 96);
        if (available_width > min_left + min_right)
            split = (std::max)(min_left, (std::min)(split, available_width - min_right));
    }
    const int left_right = use_browser ? (std::max)(x, x + split - np_gap / 2) : right;
    const int right_left = use_browser ? (std::min)(right, x + split + np_gap / 2) : right;

    // The splitter: a thin line in the gap, thicker and highlighted while hovered or dragged.
    m_split_rc = RECT();
    if (use_browser && right_left > left_right && rc.bottom - pad > top) {
        m_split_rc = { left_right, top, right_left, rc.bottom - pad };
        m_split_x0 = x;
        m_split_w = available_width;
        const bool active = m_split_hot || m_split_drag;
        const int bar_w = (std::max)(1, MulDiv(active ? 3 : 1, dpi, 96));
        const int mid = (left_right + right_left) / 2;
        const RECT bar = { mid - bar_w / 2, top, mid - bar_w / 2 + bar_w, rc.bottom - pad };
        HBRUSH bar_brush = CreateSolidBrush(active ? m_accent : mix(m_fg, m_bg, 25));
        FillRect(dc, &bar, bar_brush);
        DeleteObject(bar_brush);
    }

    // Selected Artist tab: a search box and a compact list of artist names above the information,
    // together about 20% of the column height. The browser keeps the full height on the right.
    if (picker_shown()) {
        const int col_h = (std::max)(0, static_cast<int>(rc.bottom) - pad - top);
        const int sh = line_h + MulDiv(4, dpi, 96);
        const int list_gap = MulDiv(4, dpi, 96);
        const int block_h = (std::max)(col_h * 20 / 100, sh + list_gap + 3 * line_h);

        RECT frame = { x, y, left_right, y + sh };
        if (frame.right > frame.left + MulDiv(40, dpi, 96)) paint_search_box(dc, frame, dpi);

        const int list_top = y + sh + list_gap;
        const int list_bottom = (std::max)(list_top, top + block_h);
        m_prow_h = line_h;
        m_pick_rc = { x, list_top, left_right, list_bottom };
        m_pvisible = list_bottom > list_top ? static_cast<size_t>((list_bottom - list_top) / line_h) : 0;
        const size_t n = m_order.size();
        m_pmax_scroll = n > m_pvisible ? n - m_pvisible : 0;

        if (m_pick_reveal && m_pvisible > 0) { // show the picked artist (e.g. adopted from the table)
            m_pick_reveal = false;
            for (size_t pos = 0; pos < n; ++pos) {
                if (m_rows[m_order[pos]].mbid != m_pick_mbid) continue;
                if (pos < m_pscroll || pos >= m_pscroll + m_pvisible)
                    m_pscroll = pos > m_pvisible / 2 ? pos - m_pvisible / 2 : 0;
                break;
            }
        }
        if (m_pscroll > m_pmax_scroll) m_pscroll = m_pmax_scroll;

        const int sb_width = MulDiv(12, dpi, 96);
        const bool need_sb = n > m_pvisible && m_pvisible > 0;
        const int names_right = need_sb ? left_right - sb_width - MulDiv(2, dpi, 96) : left_right;
        if (n == 0) {
            const wchar_t* msg = !m_rows_loaded ? L"Loading artists..."
                : m_rows.empty() ? L"No artists in the database yet."
                : L"No artists match the search.";
            draw_text(dc, x + pad / 2, list_top, left_right, line_h, msg, m_dim);
        }
        for (size_t i = 0; i < m_pvisible && m_pscroll + i < n; ++i) {
            const artist_list_item& a = m_rows[m_order[m_pscroll + i]];
            const int ry = list_top + static_cast<int>(i) * line_h;
            const bool picked = a.mbid == m_pick_mbid;
            if (picked) {
                RECT row = { x, ry, names_right, ry + line_h };
                HBRUSH hb = CreateSolidBrush(mix(m_accent, m_bg, 35));
                FillRect(dc, &row, hb);
                DeleteObject(hb);
            }
            draw_text(dc, x + pad / 2, ry, names_right, line_h, widen(a.name), m_fg);
        }
        if (need_sb)
            { const RECT hover = { x, list_top, left_right, list_bottom };
              draw_scrollbar(dc, left_right - sb_width, list_top, list_bottom, dpi, n, m_pvisible, m_pscroll, &hover); }

        y = list_bottom + row_gap;
    }

    // Row 1: Now Playing : <artist>   (Selected Artist : <artist> on the Selected Artist tab)
    const std::wstring title_prefix = m_view == 3 ? L"Selected Artist : " : L"Now Playing : ";
    std::wstring status;
    COLORREF colour = m_dim;
    switch (m_np_state) {
    case mbdb_activity::np_idle:      status = widen(m_np_label); break;
    case mbdb_activity::np_stopped:   status = L"Now Playing : Stopped"; break;
    case mbdb_activity::np_searching: status = L"Looking up: " + widen(m_np_label); colour = m_accent; break;
    case mbdb_activity::np_found:
        // The stored artist name once the record is loaded; until then what is being looked up.
        status = title_prefix + widen(m_np_has_record && !m_np_record.name.empty() ? m_np_record.name : m_np_label);
        colour = m_fg;
        break;
    case mbdb_activity::np_not_found: status = widen(m_np_label); colour = m_warn; break;
    }
    draw_text(dc, x, y, left_right, line_h, status, colour);
    y += line_h + row_gap;

    // Row 2: [Show raw JSON]
    const int padx = MulDiv(10, dpi, 96);
    const int bw = (std::max)(text_width(dc, L"Show raw JSON"), text_width(dc, L"Hide raw JSON")) + 2 * padx;
    m_btn[5] = { x, y, x + bw, y + line_h };
    draw_button(dc, 5, m_np_raw ? L"Hide raw JSON" : L"Show raw JSON");

    // Toggle: open the playing artist's MusicBrainz page in the browser when the artist changes.
    // On the same row when it fits, otherwise on the row below.
    int tw = text_width(dc, auto_open_label(false, 0));
    for (unsigned i = 0; i < 5; ++i) tw = (std::max)(tw, text_width(dc, auto_open_label(true, i)));
    tw += 2 * padx; // as wide as the longest choice, so the button does not change size
    m_btn[8] = RECT();
    if (use_browser) {
        int tx = x + bw + MulDiv(6, dpi, 96);
        if (tx + tw > left_right) { y += line_h + row_gap; tx = x; }
        m_btn[8] = { tx, y, (std::min)(static_cast<int>(left_right), tx + tw), y + line_h };
        draw_button(dc, 8, auto_open_label(mbdb_prefs::auto_load_artist_page(), mbdb_prefs::auto_page_source()));
    }

    // Selected Artist tab: show or hide the search box and artist list above.
    m_btn[9] = RECT();
    if (m_view == 3) {
        const std::wstring list_show = L"Show artist list", list_hide = L"Hide artist list";
        const int lw = (std::max)(text_width(dc, list_show), text_width(dc, list_hide)) + 2 * padx;
        int lx = (use_browser ? static_cast<int>(m_btn[8].right) : x + bw) + MulDiv(6, dpi, 96);
        if (lx + lw > left_right) { y += line_h + row_gap; lx = x; }
        m_btn[9] = { lx, y, (std::min)(static_cast<int>(left_right), lx + lw), y + line_h };
        draw_button(dc, 9, picker_shown() ? list_hide : list_show);
    }
    y += line_h + row_gap;

const RECT info = {
    x,
    y,
    left_right,
    rc.bottom - pad
};

const RECT webpage = {
    right_left,
    top,
    right,
    rc.bottom - pad
};

const int min_width = MulDiv(20, dpi, 96);
const int min_height = MulDiv(20, dpi, 96);

const bool valid_info =
    info.right - info.left > min_width &&
    info.bottom - info.top > min_height;

const bool valid_webpage =
    webpage.right - webpage.left > min_width &&
    webpage.bottom - webpage.top > min_height;

if (m_info.IsWindow()) {
    if (valid_info)
        position_info(info);
}
else if (valid_info) {
    // Keep your existing unavailable-Rich-Edit message here,
    // but draw it using the left-hand "info" rectangle.
}

if (use_browser && valid_webpage) {
    m_webview.set_dark(m_dark || mbdb_prefs::force_dark_browser());
    m_webview.set_block_ads(mbdb_prefs::block_ads_in_browser());
    m_webview.set_bounds(webpage);

    const bool editing = m_host && m_host->is_edit_mode();
    m_webview.show(!editing && np_view());
}
else {
    m_webview.show(false);
}
}

// ------------------------------------------------------------ splitter -----

bool activity_window::splitter_mouse_down(POINT pt) {
    if (!PtInRect(&m_split_rc, pt)) return false;
    m_split_drag = true;
    m_split_grab = pt.x - (m_split_rc.left + m_split_rc.right) / 2; // keep the grabbed point under the cursor
    SetCapture();
    Invalidate(FALSE);
    return true;
}

void activity_window::splitter_mouse_move(POINT pt) {
    if (!m_split_drag || m_split_w <= 0) return;
    const int centre = pt.x - m_split_grab;
    long long permille = static_cast<long long>(centre - m_split_x0) * 1000 / m_split_w;
    permille = (std::max)(100LL, (std::min)(permille, 800LL)); // the layout also keeps a minimum width per side
    if (static_cast<unsigned>(permille) != mbdb_prefs::now_playing_split()) {
        mbdb_prefs::set_now_playing_split(static_cast<unsigned>(permille));
        Invalidate(FALSE);
    }
}

void activity_window::splitter_mouse_up() {
    if (!m_split_drag) return;
    m_split_drag = false;
    ReleaseCapture();
    Invalidate(FALSE);
}
