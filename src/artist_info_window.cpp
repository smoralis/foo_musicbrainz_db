#include "stdafx.h"
#include "ui_font.h"

#include <helpers/DarkMode.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <utility>
#include <cctype>
#include <cwctype>
#include <initializer_list>
#include <cstdlib>
#include <cstring>

#include <richedit.h>
#include <commctrl.h>
#pragma comment(lib, "comctl32.lib")
#include <shellapi.h>

#include "artist_info_window.h"
#include "artist_info_view.h"
#include "artist_table.h"
#include "bg_tasks.h"
#include "resource.h"
#include <uxtheme.h>

#pragma comment(lib, "uxtheme.lib")


using json = nlohmann::json;

namespace {

    // ------------------------------------------------------------- Rich Edit --

    HMODULE load_richedit() {
        static HMODULE module = LoadLibraryW(L"Msftedit.dll");
        return module;
    }

    std::wstring utf8_to_wide(const std::string& value) {
        const pfc::stringcvt::string_wide_from_utf8 wide(value.c_str());
        return std::wstring(wide.get_ptr());
    }

    bool is_web_url(const std::wstring& url) {
        return url.compare(0, 7, L"http://") == 0 ||
            url.compare(0, 8, L"https://") == 0;
    }

    bool is_mbid(const std::wstring& value) {
        if (value.size() != 36) return false;

        for (size_t i = 0; i < value.size(); ++i) {
            if (i == 8 || i == 13 || i == 18 || i == 23) {
                if (value[i] != L'-') return false;
            }
            else {
                const wchar_t c = value[i];

                if (!((c >= L'0' && c <= L'9') ||
                    (c >= L'a' && c <= L'f') ||
                    (c >= L'A' && c <= L'F'))) {
                    return false;
                }
            }
        }

        return true;
    }

    // Select a Rich Edit character range using its extended character positions.
    void set_rich_selection(HWND edit, LONG start, LONG end) {
        CHARRANGE range{};
        range.cpMin = start;
        range.cpMax = end;

        ::SendMessageW(
            edit,
            EM_EXSETSEL,
            0,
            reinterpret_cast<LPARAM>(&range)
        );
    }

    // Ask the Windows theme engine to use its dark scrollbar treatment.
    // DarkMode_Explorer is supported by current Windows 10/11 theme builds.
    void apply_rich_edit_scrollbar_theme(HWND edit, bool dark) {
        if (!edit || !::IsWindow(edit)) return;

        ::SetWindowTheme(
            edit,
            dark ? L"DarkMode_Explorer" : nullptr,
            nullptr
        );

        // Force the non-client scrollbar area to repaint after theme changes.
        ::SetWindowPos(
            edit,
            nullptr,
            0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
            SWP_NOACTIVATE | SWP_FRAMECHANGED
        );
        ::RedrawWindow(
            edit,
            nullptr,
            nullptr,
            RDW_INVALIDATE | RDW_FRAME | RDW_ERASE
        );
    }

    // ------------------------------------------------------------- JSON -------

    std::string json_string(const json& j, const char* key) {
        if (!j.is_object()) return {};

        const auto it = j.find(key);

        return (it != j.end() && it->is_string())
            ? it->get<std::string>()
            : std::string();
    }

    std::string join_counted(const json& arr) {
        std::string out;

        if (!arr.is_array()) return out;

        for (const auto& e : arr) {
            const std::string name = json_string(e, "name");
            if (name.empty()) continue;

            if (!out.empty()) out += ", ";

            out += name;

            const auto c = e.find("count");

            if (c != e.end() &&
                c->is_number_integer() &&
                c->get<long long>() > 0) {
                out += " (" + std::to_string(c->get<long long>()) + ")";
            }
        }

        return out;
    }

    std::string join_strings(const json& arr) {
        std::string out;

        if (!arr.is_array()) return out;

        for (const auto& e : arr) {
            if (!e.is_string()) continue;

            if (!out.empty()) out += ", ";

            out += e.get<std::string>();
        }

        return out;
    }

    // ------------------------------------------------------------- formatting -

    enum class format_kind {
        heading,
        label,
        hyperlink,
        json_key,
        json_string,
        json_number,
        json_literal,
        box // a group of lines drawn inside a rounded outline (see draw_group_boxes)
    };

    struct format_range {
        LONG start;
        LONG end;
        format_kind kind;
    };


    struct rich_document {
        std::wstring text;
        std::vector<format_range> ranges;

        LONG position() const {
            return static_cast<LONG>(text.length());
        }

        // RichEdit uses a single CR character for a paragraph break.
        // Normalize CRLF and LF to CR so range offsets stay aligned.
        void append_wide(const std::wstring& value) {
            for (size_t i = 0; i < value.length(); ++i) {
                const wchar_t ch = value[i];

                if (ch == L'\r') {
                    text += L'\r';

                    // Skip the LF in a CRLF pair.
                    if (i + 1 < value.length() && value[i + 1] == L'\n') {
                        ++i;
                    }
                }
                else if (ch == L'\n') {
                    text += L'\r';
                }
                else {
                    text += ch;
                }
            }
        }

        void append(const std::string& value) {
            append_wide(utf8_to_wide(value));
        }

        void plain(const std::string& value) {
            append(value);
        }

        void section(const char* title) {
            if (!text.empty()) {
                text += L'\r';
            }

            const LONG start = position();
            append(title);
            const LONG end = position();

            ranges.push_back({
                start,
                end,
                format_kind::heading
                });

            text += L'\r';
        }

        void line(const char* label, const std::string& value) {
            if (value.empty()) return;

            const LONG label_start = position();
            append(label);
            const LONG label_end = position();

            text += L": ";

            ranges.push_back({
                label_start,
                label_end,
                format_kind::label
                });

            const LONG value_start = position();
            append(value);
            const LONG value_end = position();

            if (strcmp(label, "MBID") == 0 &&
                is_mbid(utf8_to_wide(value))) {
                ranges.push_back({
                    value_start,
                    value_end,
                    format_kind::hyperlink
                    });
            }

            text += L'\r';
        }

        void link(const std::string& label, const std::string& url) {
            if (url.empty()) return;

            const LONG label_start = position();
            append(label);
            const LONG label_end = position();

            text += L": ";

            ranges.push_back({
                label_start,
                label_end,
                format_kind::label
                });

            const LONG link_start = position();
            append(url);
            const LONG link_end = position();

            ranges.push_back({
                link_start,
                link_end,
                format_kind::hyperlink
                });

            text += L'\r';
        }

        // A group of links: a bold title, then one line per link, all inside a box.
        void group_title(const std::string& title) {
            const LONG start = position();
            append(title);
            ranges.push_back({ start, position(), format_kind::label });
            text += L'\r';
        }

        void link_line(const std::string& url) {
            const LONG start = position();
            append(url);
            ranges.push_back({ start, position(), format_kind::hyperlink });
            text += L'\r';
        }

        void text_line(const std::string& value) {
            append(value);
            text += L'\r';
        }

        void box(LONG start) {
            ranges.push_back({ start, position(), format_kind::box });
        }

        void merge(const rich_document& other) {
            const LONG offset = position();

            text += other.text;

            for (const auto& r : other.ranges) {
                ranges.push_back({
                    r.start + offset,
                    r.end + offset,
                    r.kind
                    });
            }
        }
    };



    // Puts the content of every section (the lines under a heading) in a box, like the groups of
    // external links. Sections that already contain boxes of their own are left as they are.
    void box_sections(rich_document& doc) {
        std::vector<format_range> heads;
        for (const auto& r : doc.ranges)
            if (r.kind == format_kind::heading) heads.push_back(r);
        std::sort(heads.begin(), heads.end(), [](const format_range& a, const format_range& b) { return a.start < b.start; });

        std::vector<format_range> boxes;
        for (size_t i = 0; i < heads.size(); ++i) {
            const LONG content_start = heads[i].end + 1; // the heading's own line break
            LONG content_end = i + 1 < heads.size() ? heads[i + 1].start : doc.position();
            // the blank line that separates sections stays outside the box
            if (content_end - 2 >= content_start && doc.text[content_end - 1] == L'\r' && doc.text[content_end - 2] == L'\r')
                --content_end;
            if (content_end <= content_start) continue;

            bool has_own_boxes = false;
            for (const auto& r : doc.ranges)
                if (r.kind == format_kind::box && r.start >= content_start && r.end <= content_end) has_own_boxes = true;
            if (!has_own_boxes) boxes.push_back({ content_start, content_end, format_kind::box });
        }
        doc.ranges.insert(doc.ranges.end(), boxes.begin(), boxes.end());
    }

    // ------------------------------------------------------------- JSON syntax -

    void highlight_json(rich_document& doc, size_t start) {
        const std::wstring& s = doc.text;

        size_t i = start;

        auto add_range = [&](size_t begin, size_t end, format_kind kind) {
            if (end <= begin) return;

            doc.ranges.push_back({
                static_cast<LONG>(begin),
                static_cast<LONG>(end),
                kind
                });
            };

        while (i < s.size()) {
            const wchar_t c = s[i];

            if (iswspace(c)) {
                ++i;
                continue;
            }

            // JSON strings and property names.
            if (c == L'"') {
                const size_t begin = i++;

                while (i < s.size()) {
                    if (s[i] == L'\\') {
                        i += (i + 1 < s.size()) ? 2 : 1;
                        continue;
                    }

                    if (s[i++] == L'"') break;
                }

                size_t next = i;

                while (next < s.size() && iswspace(s[next])) {
                    ++next;
                }

                const bool is_key =
                    next < s.size() && s[next] == L':';

                add_range(
                    begin,
                    i,
                    is_key ? format_kind::json_key
                    : format_kind::json_string
                );

                continue;
            }

            // JSON numbers.
            if (c == L'-' || (c >= L'0' && c <= L'9')) {
                const size_t begin = i++;

                while (i < s.size()) {
                    const wchar_t n = s[i];

                    if ((n >= L'0' && n <= L'9') ||
                        n == L'.' || n == L'e' ||
                        n == L'E' || n == L'+' || n == L'-') {
                        ++i;
                    }
                    else {
                        break;
                    }
                }

                add_range(begin, i, format_kind::json_number);
                continue;
            }

            // true, false and null.
            if (c == L't' || c == L'f' || c == L'n') {
                const size_t begin = i;

                while (i < s.size() &&
                    ((s[i] >= L'a' && s[i] <= L'z') ||
                        (s[i] >= L'A' && s[i] <= L'Z'))) {
                    ++i;
                }

                add_range(begin, i, format_kind::json_literal);
                continue;
            }

            ++i;
        }
    }

    // ------------------------------------------------------------- artist data -

    struct artist_content {
        rich_document main;
        rich_document raw;
    };

    artist_content build_content(
        const artist_list_item& item,
        const artist_record* rec) {

        artist_content content;

        rich_document& out = content.main;

        const std::string& name =
            (rec && !rec->name.empty()) ? rec->name : item.name;

        json j;
        bool parsed = false;

        if (rec && !rec->raw_json.empty()) {
            try {
                j = json::parse(rec->raw_json);
                parsed = j.is_object();
            }
            catch (const std::exception&) {
                parsed = false;
            }
        }

        // Artist
        out.section("ARTIST");

        out.line("Name", name);

        if (parsed) {
            out.line("Sort name", json_string(j, "sort-name"));
        }

        out.line("MBID", item.mbid);
        out.line("Type", rec ? rec->type : item.type);

        if (parsed) {
            out.line("Gender", json_string(j, "gender"));
        }

        out.line("Country", rec ? rec->country : item.country);

        if (rec) {
            out.line("Disambiguation", rec->disambiguation);
        }

        // Location and activity
        if (rec) {
            out.section("LOCATION & ACTIVITY");

            out.line("Area", rec->area);
            out.line("Begin area", rec->begin_area);
            out.line("End area", rec->end_area);
            out.line("Begin date", rec->begin_date);
            out.line("End date", rec->end_date);
        }

        // Identifiers
        if (parsed) {
            out.section("IDENTIFIERS");

            const auto isnis = j.find("isnis");

            if (isnis != j.end()) {
                out.line("ISNI", join_strings(*isnis));
            }

            const auto ipis = j.find("ipis");

            if (ipis != j.end()) {
                out.line("IPI", join_strings(*ipis));
            }
        }

        // Music profile
        if (parsed) {
            std::string rating;

            const auto r = j.find("rating");

            if (r != j.end() && r->is_object()) {
                const auto v = r->find("value");

                if (v != r->end() && v->is_number()) {
                    rating = std::to_string(v->get<double>());

                    const auto last = rating.find_last_not_of('0');

                    if (last != std::string::npos) {
                        rating.erase(last + 1);
                    }

                    if (!rating.empty() && rating.back() == '.') {
                        rating.pop_back();
                    }

                    const auto votes = r->find("votes-count");

                    if (votes != r->end() && votes->is_number_integer()) {
                        rating += " (" +
                            std::to_string(votes->get<long long>()) +
                            " votes)";
                    }
                }
            }

            const std::string genres =
                j.contains("genres") ? join_counted(j["genres"]) : "";

            const std::string tags =
                j.contains("tags") ? join_counted(j["tags"]) : "";

            if (!rating.empty() || !genres.empty() || !tags.empty()) {
                out.section("MUSIC PROFILE");

                out.line("Rating", rating);
                out.line("Genres", genres);
                out.line("Tags", tags);
            }
        }

        // Aliases
        if (parsed) {
            const auto aliases = j.find("aliases");

            if (aliases != j.end() &&
                aliases->is_array() &&
                !aliases->empty()) {

                rich_document aliases_doc;

                for (const auto& a : *aliases) {
                    const std::string alias = json_string(a, "name");

                    if (alias.empty()) continue;

                    const std::string type = json_string(a, "type");

                    aliases_doc.line(
                        type.empty() ? "Alias" : type.c_str(),
                        alias
                    );
                }

                if (!aliases_doc.text.empty()) {
                    rich_document section;
                    section.section("ALIASES");
                    section.merge(aliases_doc);
                    out.merge(section);
                }
            }
        }

        // External links
        if (parsed) {
            const auto relations = j.find("relations");

            if (relations != j.end() && relations->is_array()) {
                rich_document links_doc;

                // Links grouped by type (sorted by name), each group in its own box.
                struct link_item { std::string url; bool web; };
                auto lower = [](std::string v) {
                    for (auto& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    return v;
                };
                std::map<std::string, std::vector<link_item>> groups;
                std::map<std::string, std::string> titles;

                for (const auto& relation : *relations) {
                    if (!relation.is_object()) continue;

                    const auto u = relation.find("url");

                    if (u == relation.end() || !u->is_object()) {
                        continue;
                    }

                    const std::string url = json_string(*u, "resource");

                    if (url.empty()) continue;

                    std::string type = json_string(relation, "type");

                    if (type.empty()) type = "Link";

                    const std::string key = lower(type);
                    auto& items = groups[key];
                    bool duplicate = false;
                    for (const auto& item : items) if (item.url == url) duplicate = true;
                    if (duplicate) continue;

                    if (!titles.count(key)) {
                        std::string title = type;
                        if (!title.empty() && title[0] >= 'a' && title[0] <= 'z')
                            title[0] = static_cast<char>(title[0] - 'a' + 'A');
                        titles[key] = title;
                    }
                    items.push_back({ url, url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0 });
                }

                for (const auto& group : groups) {
                    const LONG box_start = links_doc.position();
                    links_doc.group_title(titles[group.first]);
                    for (const auto& item : group.second) {
                        if (item.web) links_doc.link_line(item.url);
                        else links_doc.text_line(item.url);
                    }
                    links_doc.box(box_start);
                    links_doc.text += L'\r'; // a small gap before the next box
                }

                if (!links_doc.text.empty()) {
                    rich_document section;
                    section.section("EXTERNAL LINKS");
                    section.merge(links_doc);
                    out.merge(section);
                }
            }
        }

        // Annotation
        if (parsed) {
            const std::string annotation = json_string(j, "annotation");

            if (!annotation.empty()) {
                out.section("ANNOTATION");
                out.plain(annotation);
                out.plain("\r\n");
            }
        }

        if (!parsed) {
            out.section("INFORMATION");
            out.plain("No full MusicBrainz record is stored for this artist.\r\n");
        }

        box_sections(out);

        // Raw JSON
        if (parsed) {
            content.raw.section("RAW JSON");

            const size_t json_start = content.raw.text.size();

            content.raw.plain(
                j.dump(2, ' ', false, json::error_handler_t::replace)
            );

            content.raw.plain("\r\n");

            // JSON syntax highlighting is applied only to this document.
            highlight_json(content.raw, json_start);
        }

        return content;
    }

    // ------------------------------------------------------------- shared rendering --
    // Used by the info dialog and by the activity panel's "Now playing" tab.

    // Face and size of the body text (headings are 20% larger). Taken from the host
    // UI's font so the info views follow Default UI / Columns UI font settings.
    struct info_font {
        std::wstring face = L"Segoe UI";
        LONG twips = 200; // 10 pt
        bool bold = false;
        bool italic = false;
        BYTE charset = DEFAULT_CHARSET;
    };

    info_font describe_font(HFONT font) {
        info_font f;
        if (!font) return f;

        LOGFONTW lf{};
        if (!::GetObjectW(font, sizeof(lf), &lf)) return f;

        // Em height from the real metrics, so positive (cell) and negative (character)
        // LOGFONT heights both give the right size.
        if (HDC dc = ::GetDC(nullptr)) {
            HGDIOBJ old = ::SelectObject(dc, font);
            TEXTMETRICW tm{};
            if (::GetTextMetricsW(dc, &tm)) {
                const int dpi = ::GetDeviceCaps(dc, LOGPIXELSY);
                const int em = tm.tmHeight - tm.tmInternalLeading;
                if (em > 0 && dpi > 0) f.twips = ::MulDiv(em, 1440, dpi);
            }
            ::SelectObject(dc, old);
            ::ReleaseDC(nullptr, dc);
        }

        if (lf.lfFaceName[0]) f.face = lf.lfFaceName;
        f.bold = lf.lfWeight >= FW_BOLD;
        f.italic = lf.lfItalic != 0;
        f.charset = lf.lfCharSet;
        return f;
    }

    struct info_theme {
        COLORREF background, text, heading, link;
        COLORREF json_key, json_string, json_number, json_literal;
        info_font font;
    };

    info_theme make_theme(bool dark) {
        info_theme t{};
        t.font = describe_font(mbdb_ui_default_font()); // the active UI's font; Segoe UI if unknown

        if (dark) {
            t.background = RGB(30, 30, 30);
            t.text = RGB(220, 220, 220);
            t.heading = RGB(130, 180, 240);
            t.link = RGB(100, 175, 255);
            t.json_key = RGB(156, 220, 150);
            t.json_string = RGB(206, 145, 120);
            t.json_number = RGB(181, 206, 168);
            t.json_literal = RGB(197, 134, 192);
        }
        else {
            t.background = RGB(255, 255, 255);
            t.text = RGB(35, 35, 35);
            t.heading = RGB(50, 115, 190);
            t.link = RGB(35, 115, 205);
            t.json_key = RGB(0, 0, 255);
            t.json_string = RGB(163, 21, 21);
            t.json_number = RGB(9, 134, 88);
            t.json_literal = RGB(128, 0, 128);
        }

        return t;
    }

    // ---- Hyperlinks --------------------------------------------------------------------
    // Wine's rich edit control draws CFE_LINK text in its own dark blue whatever colour is
    // set, and does not send EN_LINK for it. Hyperlinks are therefore drawn as ordinary
    // coloured, underlined text (so the theme / highlight colour is used), and clicks on them
    // are detected here and reported to the parent as the same EN_LINK notification the rest
    // of the code already handles.

    // Hyperlinks are always drawn and handled by the component itself (see above) instead of
    // relying on the control's own link support. The earlier idea of doing this only when
    // Wine is detected did not take effect reliably, and the result looks the same on Windows.
    bool use_custom_links() {
        return true;
    }

    struct link_span { LONG start; LONG end; };
    std::map<HWND, std::vector<link_span>> g_wine_links; // UI thread only; per Rich Edit
    std::map<HWND, std::vector<link_span>> g_boxes;      // groups drawn inside an outline
    std::map<HWND, COLORREF> g_box_border;               // colour of that outline

    // ---- Overlay scrollbar -----------------------------------------------------------------
    // The native scrollbar of a Rich Edit is wide and always visible. These controls have none:
    // a thin rounded thumb is drawn over the right edge while the pointer is over the control
    // (or the thumb is dragged), and the control keeps a right margin for it. Scrolling itself
    // (wheel, keys, EM_SETSCROLLPOS) is the control's own.
    struct overlay_scroll {
        bool over = false, dragging = false, drawn = false;
        int grab = 0;
        COLORREF fg = RGB(200, 200, 200), bg = RGB(30, 30, 30);
    };
    std::map<HWND, overlay_scroll> g_scroll;

    COLORREF blend_colors(COLORREF fg, COLORREF bg, int pct) {
        auto mix_channel = [pct](int f, int b) { return b + (f - b) * pct / 100; };
        return RGB(mix_channel(GetRValue(fg), GetRValue(bg)), mix_channel(GetGValue(fg), GetGValue(bg)), mix_channel(GetBValue(fg), GetBValue(bg)));
    }

    int control_dpi(HWND wnd) {
        HDC dc = ::GetDC(wnd);
        const int dpi = dc ? ::GetDeviceCaps(dc, LOGPIXELSY) : 96;
        if (dc) ::ReleaseDC(wnd, dc);
        return dpi > 0 ? dpi : 96;
    }

    int scroll_zone_px(HWND wnd) { return MulDiv(10, control_dpi(wnd), 96); }

    struct scroll_geometry {
        bool valid = false;
        int pos = 0, doc = 0, view = 0, line = 16; // pixels: scroll position, document height, visible height, a text line
        RECT track{}, thumb{};
    };

    scroll_geometry compute_scroll(HWND wnd) {
        scroll_geometry g;
        RECT client{};
        ::GetClientRect(wnd, &client);
        g.view = client.bottom - client.top;
        POINT p{};
        ::SendMessageW(wnd, EM_GETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&p));
        g.pos = p.y;
        GETTEXTLENGTHEX request{ GTL_NUMCHARS, 1200 };
        const LONG length = static_cast<LONG>(::SendMessageW(wnd, EM_GETTEXTLENGTHEX, reinterpret_cast<WPARAM>(&request), 0));
        if (length <= 0 || g.view <= 0) return g;

        POINTL last{};
        ::SendMessageW(wnd, EM_POSFROMCHAR, reinterpret_cast<WPARAM>(&last), length - 1);
        HDC dc = ::GetDC(wnd);
        TEXTMETRICW tm{};
        int dpi = 96;
        if (dc) {
            dpi = ::GetDeviceCaps(dc, LOGPIXELSY);
            HFONT font = reinterpret_cast<HFONT>(::SendMessageW(wnd, WM_GETFONT, 0, 0));
            HGDIOBJ old_font = font ? ::SelectObject(dc, font) : nullptr;
            ::GetTextMetricsW(dc, &tm);
            if (old_font) ::SelectObject(dc, old_font);
            ::ReleaseDC(wnd, dc);
        }
        g.line = (std::max)(8, static_cast<int>(tm.tmHeight));
        g.doc = g.pos + last.y + tm.tmHeight;
        if (g.doc <= g.view + 1) return g; // everything fits: no scrollbar

        const int zone = MulDiv(10, dpi, 96);
        g.track = { client.right - zone, client.top + 2, client.right, client.bottom - 2 };
        const int track_h = g.track.bottom - g.track.top;
        const int min_thumb = (std::min)(track_h, MulDiv(24, dpi, 96));
        int thumb_h = static_cast<int>(static_cast<double>(track_h) * g.view / g.doc);
        thumb_h = (std::min)(track_h, (std::max)(min_thumb, thumb_h));
        const int range = g.doc - g.view;
        const int travel = track_h - thumb_h;
        const int top = g.track.top + (range > 0 ? static_cast<int>(static_cast<double>(travel) * (std::min)(g.pos, range) / range) : 0);
        g.thumb = { g.track.left, top, g.track.right, top + thumb_h };
        g.valid = true;
        return g;
    }

    void set_scroll_position(HWND wnd, int y) {
        POINT target = { 0, (std::max)(0, y) };
        ::SendMessageW(wnd, EM_SETSCROLLPOS, 0, reinterpret_cast<LPARAM>(&target));
    }

    void invalidate_scroll_zone(HWND wnd) {
        RECT client{};
        ::GetClientRect(wnd, &client);
        RECT zone = { client.right - scroll_zone_px(wnd), client.top, client.right, client.bottom };
        ::InvalidateRect(wnd, &zone, FALSE);
    }

    void draw_scroll_overlay(HWND wnd) {
        const auto it = g_scroll.find(wnd);
        if (it == g_scroll.end()) return;
        overlay_scroll& state = it->second;
        state.drawn = false;
        if (!state.over && !state.dragging) return;
        const scroll_geometry g = compute_scroll(wnd);
        if (!g.valid) return;
        HDC dc = ::GetDC(wnd);
        if (!dc) return;
        const int thin = (std::max)(3, MulDiv(6, ::GetDeviceCaps(dc, LOGPIXELSY), 96));
        const int cx = (g.thumb.left + g.thumb.right) / 2;
        const COLORREF colour = blend_colors(state.fg, state.bg, state.dragging ? 60 : 42);
        HBRUSH brush = ::CreateSolidBrush(colour);
        HPEN pen = ::CreatePen(PS_SOLID, 1, colour);
        HGDIOBJ old_brush = ::SelectObject(dc, brush);
        HGDIOBJ old_pen = ::SelectObject(dc, pen);
        ::RoundRect(dc, cx - thin / 2, g.thumb.top + 1, cx - thin / 2 + thin, g.thumb.bottom - 1, thin, thin);
        ::SelectObject(dc, old_pen);
        ::SelectObject(dc, old_brush);
        ::DeleteObject(pen);
        ::DeleteObject(brush);
        ::ReleaseDC(wnd, dc);
        state.drawn = true;
    }

    bool wine_link_at(HWND edit, POINT pt, CHARRANGE& out) {
        const auto it = g_wine_links.find(edit);
        if (it == g_wine_links.end()) return false;
        POINTL p = { pt.x, pt.y };
        const LONG index = static_cast<LONG>(::SendMessageW(edit, EM_CHARFROMPOS, 0, reinterpret_cast<LPARAM>(&p)));
        for (const auto& span : it->second) {
            if (index >= span.start && index < span.end) {
                out.cpMin = span.start;
                out.cpMax = span.end;
                return true;
            }
        }
        return false;
    }

    std::wstring get_link_target(LPNMHDR hdr); // defined further down

    // Sends the EN_LINK notification the parent window handles for a click on a link.
    void notify_link(HWND edit, const CHARRANGE& range, WPARAM wp, LPARAM lp) {
        ENLINK link{};
        link.nmhdr.hwndFrom = edit;
        link.nmhdr.idFrom = static_cast<UINT_PTR>(::GetDlgCtrlID(edit));
        link.nmhdr.code = EN_LINK;
        link.msg = WM_LBUTTONUP;
        link.wParam = wp;
        link.lParam = lp;
        link.chrg = range;
        ::SendMessageW(::GetParent(edit), WM_NOTIFY, link.nmhdr.idFrom, reinterpret_cast<LPARAM>(&link));
    }

    void put_text_on_clipboard(HWND owner, const std::wstring& text) {
        if (text.empty() || !::OpenClipboard(owner)) return;
        ::EmptyClipboard();
        const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
        if (HGLOBAL mem = ::GlobalAlloc(GMEM_MOVEABLE, bytes)) {
            if (void* ptr = ::GlobalLock(mem)) {
                std::memcpy(ptr, text.c_str(), bytes);
                ::GlobalUnlock(mem);
                if (!::SetClipboardData(CF_UNICODETEXT, mem)) ::GlobalFree(mem);
            } else {
                ::GlobalFree(mem);
            }
        }
        ::CloseClipboard();
    }

    // Right-click menu of the artist text: link actions when over a link, then Copy / Select all.
    void show_text_context_menu(HWND edit, LPARAM lp) {
        POINT screen = { static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)) };
        CHARRANGE link_range{};
        bool on_link = false;
        if (screen.x == -1 && screen.y == -1) { // opened from the keyboard
            RECT rc = {};
            ::GetWindowRect(edit, &rc);
            screen = { rc.left + 8, rc.top + 8 };
        } else {
            POINT client = screen;
            ::ScreenToClient(edit, &client);
            on_link = wine_link_at(edit, client, link_range);
        }

        CHARRANGE selection{};
        ::SendMessageW(edit, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&selection));
        const bool has_selection = selection.cpMax > selection.cpMin;

        HMENU menu = ::CreatePopupMenu();
        if (on_link) {
            ::AppendMenuW(menu, MF_STRING, 1, L"Open link");
            ::AppendMenuW(menu, MF_STRING, 2, L"Copy link address");
            ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        }
        ::AppendMenuW(menu, MF_STRING | (has_selection ? 0 : MF_GRAYED), 3, L"Copy");
        ::AppendMenuW(menu, MF_STRING, 4, L"Select all");
        const int cmd = ::TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screen.x, screen.y, 0, edit, nullptr);
        ::DestroyMenu(menu);

        switch (cmd) {
        case 1:
            notify_link(edit, link_range, 0, 0);
            break;
        case 2: {
            ENLINK link{};
            link.nmhdr.hwndFrom = edit;
            link.msg = WM_LBUTTONUP;
            link.chrg = link_range;
            put_text_on_clipboard(edit, get_link_target(&link.nmhdr));
            break;
        }
        case 3:
            ::SendMessageW(edit, WM_COPY, 0, 0);
            break;
        case 4: {
            CHARRANGE all = { 0, -1 };
            ::SendMessageW(edit, EM_EXSETSEL, 0, reinterpret_cast<LPARAM>(&all));
            break;
        }
        default:
            break;
        }
    }

    // The Rich Edit control cannot draw a border around a few paragraphs in a chosen colour, so
    // after it has painted, the outline of each group is drawn over it. The text of a group is
    // indented (paragraph format) so the outline sits around it without touching the text.
    void draw_group_boxes(HWND wnd) {
        const auto it = g_boxes.find(wnd);
        if (it == g_boxes.end() || it->second.empty()) return;
        HDC dc = ::GetDC(wnd);
        if (!dc) return;

        RECT client{};
        ::GetClientRect(wnd, &client);
        const int pad = MulDiv(5, ::GetDeviceCaps(dc, LOGPIXELSY), 96);

        TEXTMETRICW tm{};
        HFONT font = reinterpret_cast<HFONT>(::SendMessageW(wnd, WM_GETFONT, 0, 0));
        HGDIOBJ old_font = font ? ::SelectObject(dc, font) : nullptr;
        ::GetTextMetricsW(dc, &tm);
        if (old_font) ::SelectObject(dc, old_font);

        const auto colour = g_box_border.find(wnd);
        HPEN pen = ::CreatePen(PS_SOLID, 1, colour != g_box_border.end() ? colour->second : RGB(128, 128, 128));
        HGDIOBJ old_pen = ::SelectObject(dc, pen);
        HGDIOBJ old_brush = ::SelectObject(dc, ::GetStockObject(NULL_BRUSH));
        ::IntersectClipRect(dc, client.left, client.top, client.right, client.bottom);

        GETTEXTLENGTHEX length_request{ GTL_NUMCHARS, 1200 };
        const LONG text_length = static_cast<LONG>(::SendMessageW(wnd, EM_GETTEXTLENGTHEX, reinterpret_cast<WPARAM>(&length_request), 0));

        for (const auto& box : it->second) {
            POINTL first{}, last{}, next{};
            ::SendMessageW(wnd, EM_POSFROMCHAR, reinterpret_cast<WPARAM>(&first), box.start);
            ::SendMessageW(wnd, EM_POSFROMCHAR, reinterpret_cast<WPARAM>(&last), box.end - 1);
            const int top = first.y - pad / 2;
            // The bottom is the top of the line after the box (lines follow each other, so that is
            // exactly where the box's last line ends, whatever the fonts); without a next line the
            // height of the control's font is the best guess.
            int bottom = last.y + tm.tmHeight + pad / 2;
            if (box.end < text_length) {
                ::SendMessageW(wnd, EM_POSFROMCHAR, reinterpret_cast<WPARAM>(&next), box.end);
                if (next.y > last.y) bottom = next.y + pad / 2;
            }
            const int left = first.x - pad;
            const int right = client.right - scroll_zone_px(wnd) - pad;
            if (bottom < client.top || top > client.bottom || right <= left) continue;
            ::RoundRect(dc, left, top, right, bottom, pad * 2, pad * 2);
        }

        ::SelectObject(dc, old_brush);
        ::SelectObject(dc, old_pen);
        ::DeleteObject(pen);
        ::ReleaseDC(wnd, dc);
    }

    LRESULT CALLBACK wine_link_proc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
        switch (msg) {
        case WM_SETCURSOR: {
            POINT pt = {};
            ::GetCursorPos(&pt);
            ::ScreenToClient(wnd, &pt);
            // Over the scrollbar strip, and while its thumb is dragged, the pointer is an arrow;
            // the text control would show its text (I-beam) cursor there.
            RECT client{};
            ::GetClientRect(wnd, &client);
            if (g_scroll[wnd].dragging || pt.x >= client.right - scroll_zone_px(wnd)) {
                ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
                return TRUE;
            }
            CHARRANGE range{};
            if (wine_link_at(wnd, pt, range)) {
                ::SetCursor(::LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;
        }
        case WM_MOUSEMOVE: {
            overlay_scroll& state = g_scroll[wnd];
            if (state.dragging) {
                const scroll_geometry g = compute_scroll(wnd);
                if (g.valid) {
                    const int travel = (g.track.bottom - g.track.top) - (g.thumb.bottom - g.thumb.top);
                    const int y = static_cast<short>(HIWORD(lp));
                    if (travel > 0) {
                        double fraction = static_cast<double>(y - state.grab - g.track.top) / travel;
                        fraction = (std::max)(0.0, (std::min)(1.0, fraction));
                        set_scroll_position(wnd, static_cast<int>(fraction * (g.doc - g.view)));
                    }
                }
                invalidate_scroll_zone(wnd);
                return 0;
            }
            if (!state.over) {
                state.over = true;
                TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, wnd, 0 };
                ::TrackMouseEvent(&tme);
                invalidate_scroll_zone(wnd);
            }
            break;
        }
        case WM_MOUSELEAVE: {
            overlay_scroll& state = g_scroll[wnd];
            if (state.over) { state.over = false; invalidate_scroll_zone(wnd); }
            break;
        }
        case WM_CAPTURECHANGED: {
            overlay_scroll& state = g_scroll[wnd];
            if (state.dragging) { state.dragging = false; invalidate_scroll_zone(wnd); }
            break;
        }
        case WM_MOUSEWHEEL: {
            // Scrolled here, not left to the control: without a native scrollbar the control's own
            // wheel handling is not something to rely on.
            const scroll_geometry g = compute_scroll(wnd);
            if (g.valid) {
                UINT lines = 3;
                ::SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
                if (lines == 0 || lines == WHEEL_PAGESCROLL) lines = 3;
                const int delta = GET_WHEEL_DELTA_WPARAM(wp);
                set_scroll_position(wnd, g.pos - delta * static_cast<int>(lines) * g.line / WHEEL_DELTA);
                invalidate_scroll_zone(wnd);
                return 0;
            }
            break;
        }
        case WM_LBUTTONDOWN: {
            const POINT pt = { static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)) };
            const scroll_geometry g = compute_scroll(wnd);
            if (g.valid && pt.x >= g.track.left) { // the scrollbar zone, not the text
                overlay_scroll& state = g_scroll[wnd];
                if (PtInRect(&g.thumb, pt)) {
                    state.dragging = true;
                    state.grab = pt.y - g.thumb.top;
                    ::SetCapture(wnd);
                } else {
                    set_scroll_position(wnd, g.pos + (pt.y < g.thumb.top ? -1 : 1) * g.view * 9 / 10);
                }
                invalidate_scroll_zone(wnd);
                return 0;
            }
            break;
        }
        case WM_LBUTTONUP: {
            overlay_scroll& drag_state = g_scroll[wnd];
            if (drag_state.dragging) {
                drag_state.dragging = false;
                ::ReleaseCapture();
                invalidate_scroll_zone(wnd);
                return 0;
            }
            const POINT pt = { static_cast<short>(LOWORD(lp)), static_cast<short>(HIWORD(lp)) };
            CHARRANGE range{};
            const LRESULT result = ::DefSubclassProc(wnd, msg, wp, lp);
            CHARRANGE selection{};
            ::SendMessageW(wnd, EM_EXGETSEL, 0, reinterpret_cast<LPARAM>(&selection));
            // A plain click, not the end of a text selection drag.
            if (selection.cpMin == selection.cpMax && wine_link_at(wnd, pt, range))
                notify_link(wnd, range, wp, lp);
            return result;
        }
        case WM_CONTEXTMENU:
            show_text_context_menu(wnd, lp);
            return 0;
        case WM_PAINT: {
            // Repaint the scrollbar zone along with the rest, so the previous thumb is erased.
            if (g_scroll[wnd].drawn) invalidate_scroll_zone(wnd);
            const LRESULT result = ::DefSubclassProc(wnd, msg, wp, lp);
            draw_group_boxes(wnd);
            draw_scroll_overlay(wnd);
            return result;
        }
        case WM_NCDESTROY:
            g_wine_links.erase(wnd);
            g_boxes.erase(wnd);
            g_box_border.erase(wnd);
            g_scroll.erase(wnd);
            ::RemoveWindowSubclass(wnd, wine_link_proc, id);
            break;
        }
        return ::DefSubclassProc(wnd, msg, wp, lp);
    }

    void install_wine_link_support(HWND edit) {
        if (use_custom_links() && edit) {
            ::SetWindowSubclass(edit, wine_link_proc, 1, 0);
            // Room on the right for the overlay scrollbar.
            ::SendMessageW(edit, EM_SETMARGINS, EC_RIGHTMARGIN, MAKELONG(0, scroll_zone_px(edit)));
        }
    }

    // Hyperlink colour that stays readable on `background`: when the wanted colour is too close
    // to the background in brightness (a dark blue link on a dark background), it is moved
    // towards white (dark background) or black (light background) until it stands out.
    COLORREF readable_link_colour(COLORREF link, COLORREF background) {
        auto luma = [](COLORREF c) { return (GetRValue(c) * 299 + GetGValue(c) * 587 + GetBValue(c) * 114) / 1000; };
        const bool dark_background = luma(background) < 128;
        const int target = dark_background ? 0xFF : 0x00;
        for (int i = 0; i < 12 && std::abs(luma(link) - luma(background)) < 120; ++i) {
            link = RGB(GetRValue(link) + (target - static_cast<int>(GetRValue(link))) / 4,
                       GetGValue(link) + (target - static_cast<int>(GetGValue(link))) / 4,
                       GetBValue(link) + (target - static_cast<int>(GetBValue(link))) / 4);
        }
        return link;
    }

    // ---- Font fallback ---------------------------------------------------------------------
    // The Rich Edit control draws a character its font lacks as an empty box when it has no font
    // fallback of its own (seen under Wine: with Segoe UI as the UI font, Japanese names show as
    // boxes, although the GDI text the panel draws itself is fine through font linking). So the
    // characters the main font cannot show are found here, and each run of them is given a font
    // that has the glyphs.

    bool glyph_ignorable(wchar_t c) {
        return c <= 0x20 || c == 0xA0 || (c >= 0x200B && c <= 0x200F) || c == 0xFE0F;
    }

    HFONT create_probe_font(const std::wstring& face) {
        return ::CreateFontW(-16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face.c_str());
    }

    // Glyph indices of `text` in `face` (0xFFFF = no glyph). With `exact`, false if the face is not
    // installed (the font mapper would silently use another one); without it, whatever font the
    // name resolves to is measured (what the Rich Edit control itself would use, e.g. a font that
    // Wine substitutes for "Segoe UI").
    bool probe_glyphs(HDC dc, const std::wstring& face, const std::wstring& text, std::vector<WORD>& out, bool exact = true) {
        HFONT font = create_probe_font(face);
        if (!font) return false;
        HGDIOBJ old = ::SelectObject(dc, font);
        wchar_t actual[LF_FACESIZE] = {};
        ::GetTextFaceW(dc, LF_FACESIZE, actual);
        bool ok = !exact || ::_wcsicmp(actual, face.c_str()) == 0;
        if (ok) {
            out.assign(text.size(), 0);
            ok = ::GetGlyphIndicesW(dc, text.c_str(), static_cast<int>(text.size()), out.data(),
                GGI_MARK_NONEXISTING_GLYPHS) != GDI_ERROR;
        }
        ::SelectObject(dc, old);
        ::DeleteObject(font);
        return ok;
    }

    bool face_covers(HDC dc, const std::wstring& face, const std::wstring& text) {
        std::vector<WORD> glyphs;
        if (!probe_glyphs(dc, face, text, glyphs)) return false;
        for (size_t i = 0; i < text.size(); ++i)
            if (!glyph_ignorable(text[i]) && glyphs[i] == 0xFFFF) return false;
        return true;
    }

    int CALLBACK collect_face(const LOGFONTW* lf, const TEXTMETRICW*, DWORD, LPARAM param) {
        auto* faces = reinterpret_cast<std::vector<std::wstring>*>(param);
        if (lf->lfFaceName[0] && lf->lfFaceName[0] != L'@') {
            const std::wstring name = lf->lfFaceName;
            if (std::find(faces->begin(), faces->end(), name) == faces->end()) faces->push_back(name);
        }
        return 1;
    }

    const std::vector<std::wstring>& installed_faces() { // last resort, built once
        static const std::vector<std::wstring> faces = [] {
            std::vector<std::wstring> v;
            if (HDC dc = ::GetDC(nullptr)) {
                LOGFONTW lf{};
                lf.lfCharSet = DEFAULT_CHARSET;
                ::EnumFontFamiliesExW(dc, &lf, reinterpret_cast<FONTENUMPROCW>(collect_face), reinterpret_cast<LPARAM>(&v), 0);
                ::ReleaseDC(nullptr, dc);
            }
            return v;
        }();
        return faces;
    }

    std::vector<std::wstring> g_working_fallbacks; // faces that already worked, tried first

    std::wstring choose_fallback_face(HDC dc, const std::wstring& run, BYTE& charset) {
        bool kana = false, hangul = false;
        for (wchar_t c : run) {
            if ((c >= 0x3040 && c <= 0x30FF) || (c >= 0x31F0 && c <= 0x31FF)) kana = true;
            if ((c >= 0xAC00 && c <= 0xD7AF) || (c >= 0x1100 && c <= 0x11FF) || (c >= 0x3130 && c <= 0x318F)) hangul = true;
        }
        charset = kana ? SHIFTJIS_CHARSET : hangul ? HANGEUL_CHARSET : DEFAULT_CHARSET;

        std::vector<std::wstring> candidates = g_working_fallbacks;
        auto add = [&](std::initializer_list<const wchar_t*> list) { for (auto f : list) candidates.push_back(f); };
        if (kana) add({ L"Yu Gothic UI", L"Yu Gothic", L"Meiryo UI", L"Meiryo", L"MS UI Gothic", L"MS Gothic", L"MS PGothic", L"Noto Sans CJK JP", L"Noto Sans JP" });
        else if (hangul) add({ L"Malgun Gothic", L"Noto Sans CJK KR", L"Gulim", L"Batang" });
        else add({ L"Microsoft YaHei UI", L"Microsoft YaHei", L"Microsoft JhengHei UI", L"Yu Gothic UI", L"Meiryo UI", L"SimSun", L"MingLiU", L"MS Gothic", L"Noto Sans CJK SC", L"Noto Sans CJK JP" });
        add({ L"Arial Unicode MS", L"Segoe UI Symbol", L"Segoe UI Historic", L"Segoe UI Emoji", L"Lucida Sans Unicode", L"Noto Sans", L"DejaVu Sans", L"Code2000" });

        for (const auto& face : candidates) {
            if (face_covers(dc, face, run)) {
                if (std::find(g_working_fallbacks.begin(), g_working_fallbacks.end(), face) == g_working_fallbacks.end())
                    g_working_fallbacks.push_back(face);
                return face;
            }
        }
        for (const auto& face : installed_faces()) { // nothing from the lists: any installed face that covers it
            if (face_covers(dc, face, run)) {
                g_working_fallbacks.push_back(face);
                return face;
            }
        }
        return std::wstring();
    }

    // Gives every run of characters that the document's main font cannot show a font that can.
    void apply_font_fallback(HWND edit, const rich_document& doc, const info_theme& t) {
        if (doc.text.empty()) return;
        HDC dc = ::CreateCompatibleDC(nullptr);
        if (!dc) return;

        std::vector<WORD> glyphs;
        if (probe_glyphs(dc, t.font.face, doc.text, glyphs, false)) {
            const std::wstring& text = doc.text;
            const size_t n = text.size();
            auto missing = [&](size_t k) { return glyphs[k] == 0xFFFF && !glyph_ignorable(text[k]); };
            for (size_t i = 0; i < n;) {
                if (!missing(i)) { ++i; continue; }
                size_t j = i, last = i;
                while (j < n) { // a run; a single space between two missing characters stays inside it
                    if (missing(j)) { last = j; ++j; }
                    else if (text[j] == L' ' && j + 1 < n && missing(j + 1)) ++j;
                    else break;
                }
                const std::wstring run = text.substr(i, last + 1 - i);
                BYTE charset = DEFAULT_CHARSET;
                const std::wstring face = choose_fallback_face(dc, run, charset);
                if (!face.empty()) {
                    CHARFORMAT2W cf{};
                    cf.cbSize = sizeof(cf);
                    cf.dwMask = CFM_FACE | CFM_CHARSET;
                    cf.bCharSet = charset;
                    wcsncpy_s(cf.szFaceName, face.c_str(), _TRUNCATE);
                    set_rich_selection(edit, static_cast<LONG>(i), static_cast<LONG>(last + 1));
                    ::SendMessageW(edit, EM_SETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&cf));
                }
                i = last + 1;
            }
        }
        ::DeleteDC(dc);
    }

    void format_document(HWND edit, const rich_document& doc, const info_theme& t) {
        const LONG text_length = static_cast<LONG>(doc.text.length());
        const COLORREF link_colour = readable_link_colour(t.link, t.background);
        if (use_custom_links()) g_wine_links[edit].clear();
        g_boxes[edit].clear();
        if (text_length <= 0) return;

        // Base format for the whole document first.
        CHARFORMAT2W base{};
        base.cbSize = sizeof(base);
        base.dwMask = CFM_COLOR | CFM_SIZE | CFM_FACE | CFM_CHARSET | CFM_BOLD | CFM_ITALIC | CFM_UNDERLINE | CFM_LINK;
        base.dwEffects = (t.font.bold ? CFE_BOLD : 0) | (t.font.italic ? CFE_ITALIC : 0);
        base.yHeight = t.font.twips;
        base.bCharSet = t.font.charset;
        base.crTextColor = t.text;
        wcsncpy_s(base.szFaceName, t.font.face.c_str(), _TRUNCATE);

        set_rich_selection(edit, 0, text_length);
        ::SendMessageW(edit, EM_SETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&base));

        // Then each range with its own mask and colour.
        for (const auto& r : doc.ranges) {
            if (r.start < 0 || r.end <= r.start || r.end > text_length) {
                continue;
            }

            if (r.kind == format_kind::box) { // paragraph indent now, outline when painting
                PARAFORMAT2 pf{};
                pf.cbSize = sizeof(pf);
                pf.dwMask = PFM_STARTINDENT | PFM_RIGHTINDENT;
                pf.dxStartIndent = 150; // twips: ~10 px at 96 dpi, scaled with the display
                pf.dxRightIndent = 150;
                set_rich_selection(edit, r.start, r.end);
                ::SendMessageW(edit, EM_SETPARAFORMAT, 0, reinterpret_cast<LPARAM>(&pf));
                g_boxes[edit].push_back({ r.start, r.end });
                continue;
            }

            if (r.kind == format_kind::heading) {
                // Heading lines start at the left edge of the boxes below them (the box text is
                // indented 150 twips, the outline sits ~75 twips to its left) with room under them.
                PARAFORMAT2 hpf{};
                hpf.cbSize = sizeof(hpf);
                hpf.dwMask = PFM_STARTINDENT | PFM_SPACEBEFORE | PFM_SPACEAFTER;
                hpf.dxStartIndent = 75;
                hpf.dySpaceBefore = 60; // twips, ~4 px: keeps a heading clear of the box above it
                hpf.dySpaceAfter = 120; // twips, ~8 px at 96 dpi
                set_rich_selection(edit, r.start, r.end);
                ::SendMessageW(edit, EM_SETPARAFORMAT, 0, reinterpret_cast<LPARAM>(&hpf));
            }

            CHARFORMAT2W cf{};
            cf.cbSize = sizeof(cf);

            switch (r.kind) {
            case format_kind::heading:
                cf.dwMask = CFM_BOLD | CFM_SIZE | CFM_COLOR;
                cf.dwEffects = CFE_BOLD;
                cf.yHeight = t.font.twips * 6 / 5; // headings are 20% larger
                cf.crTextColor = t.heading;
                break;

            case format_kind::label:
                cf.dwMask = CFM_BOLD | CFM_COLOR;
                cf.dwEffects = CFE_BOLD;
                cf.crTextColor = t.text;
                break;

            case format_kind::hyperlink:
                if (use_custom_links()) {
                    // Formatted in a second pass below, after everything else.
                    g_wine_links[edit].push_back({ r.start, r.end });
                    continue;
                }
                else {
                    cf.dwMask = CFM_UNDERLINE | CFM_COLOR | CFM_LINK;
                    cf.dwEffects = CFE_UNDERLINE | CFE_LINK;
                }
                cf.crTextColor = link_colour;
                break;

            case format_kind::json_key:
                cf.dwMask = CFM_COLOR;
                cf.crTextColor = t.json_key;
                break;

            case format_kind::json_string:
                cf.dwMask = CFM_COLOR;
                cf.crTextColor = t.json_string;
                break;

            case format_kind::json_number:
                cf.dwMask = CFM_COLOR;
                cf.crTextColor = t.json_number;
                break;

            case format_kind::json_literal:
                cf.dwMask = CFM_COLOR;
                cf.crTextColor = t.json_literal;
                break;
            case format_kind::box: // handled above
                break;
            }

            set_rich_selection(edit, r.start, r.end);
            ::SendMessageW(edit, EM_SETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&cf));
        }

        apply_font_fallback(edit, doc, t);

        g_scroll[edit].fg = t.text;
        g_scroll[edit].bg = t.background;

        // Outline colour: the text colour faded towards the background.
        g_box_border[edit] = RGB(
            GetRValue(t.background) + (GetRValue(t.text) - static_cast<int>(GetRValue(t.background))) * 30 / 100,
            GetGValue(t.background) + (GetGValue(t.text) - static_cast<int>(GetGValue(t.background))) * 30 / 100,
            GetBValue(t.background) + (GetBValue(t.text) - static_cast<int>(GetBValue(t.background))) * 30 / 100);

        // Hyperlinks last. CFM_LINK is in the mask but CFE_LINK is not set, which
        // also clears any link attribute Wine's own URL detection may have put on the text.
        if (use_custom_links()) {
            CHARFORMAT2W cf{};
            cf.cbSize = sizeof(cf);
            cf.dwMask = CFM_UNDERLINE | CFM_COLOR | CFM_LINK;
            cf.dwEffects = CFE_UNDERLINE;
            cf.crTextColor = link_colour;
            for (const auto& span : g_wine_links[edit]) {
                set_rich_selection(edit, span.start, span.end);
                ::SendMessageW(edit, EM_SETCHARFORMAT, SCF_SELECTION, reinterpret_cast<LPARAM>(&cf));
            }
        }

        set_rich_selection(edit, 0, 0);
    }

    // Replaces the whole content of a Rich Edit with `doc`.
    void set_document(HWND edit, const rich_document& doc, const info_theme& t) {
        ::SendMessage(edit, WM_SETREDRAW, FALSE, 0);

        set_rich_selection(edit, 0, -1);
        ::SendMessage(edit, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(L""));

        if (!doc.text.empty()) {
            SETTEXTEX st{};
            st.flags = ST_DEFAULT;
            st.codepage = 1200;
            ::SendMessage(edit, EM_SETTEXTEX, reinterpret_cast<WPARAM>(&st),
                reinterpret_cast<LPARAM>(doc.text.c_str()));
        }

        ::SendMessage(edit, EM_SETBKGNDCOLOR, 0, static_cast<LPARAM>(t.background));
        format_document(edit, doc, t);

        set_rich_selection(edit, 0, 0);
        ::SendMessage(edit, EM_SCROLLCARET, 0, 0);

        ::SendMessage(edit, WM_SETREDRAW, TRUE, 0);
        ::InvalidateRect(edit, nullptr, TRUE);
    }

    // Move get_link_target out of open_link to file scope (inside the anonymous namespace)
    std::wstring get_link_target(LPNMHDR hdr) {
        if (!hdr)
            return {};

        auto* link = reinterpret_cast<ENLINK*>(hdr);

        if (link->msg != WM_LBUTTONUP)
            return {};

        const LONG len = link->chrg.cpMax - link->chrg.cpMin;

        if (len <= 0 || len > 2048)
            return {};

        std::wstring url(static_cast<size_t>(len) + 1, L'\0');

        TEXTRANGEW range{};
        range.chrg = link->chrg;
        range.lpstrText = url.data();

        ::SendMessage(
            hdr->hwndFrom,
            EM_GETTEXTRANGE,
            0,
            reinterpret_cast<LPARAM>(&range)
        );

        url.resize(static_cast<size_t>(len));

        if (is_web_url(url))
            return url;

        if (is_mbid(url))
            return L"https://musicbrainz.org/artist/" + url;

        return {};
    }

    // Opens the web page behind a clicked link (EN_LINK notification).
    void open_link(LPNMHDR hdr) {
        std::wstring url = get_link_target(hdr);
        if (!url.empty()) {
            ::ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
    }

    // ------------------------------------------------------------- dialog ------

    class artist_info_dialog;

    // Size and position of the artist information window, kept between sessions. The
    // rectangle is the restored (not maximized/minimized) one; width 0 means nothing saved yet.
    const GUID guid_cfg_info_x = { 0x5b3a9e17, 0x6c40, 0x4d28, { 0x91, 0xa7, 0x3e, 0x0f, 0x82, 0xd6, 0x14, 0xb9 } };
    const GUID guid_cfg_info_y = { 0xe20c7d84, 0x19fb, 0x4a53, { 0xb6, 0x2e, 0x7d, 0x48, 0x01, 0xc9, 0xa5, 0x3f } };
    const GUID guid_cfg_info_w = { 0x93d1f6a0, 0x7e25, 0x4b8c, { 0x8a, 0x34, 0xc1, 0x5e, 0x96, 0x0b, 0x72, 0xd8 } };
    const GUID guid_cfg_info_h = { 0x2f84b0c3, 0xa6d9, 0x4e71, { 0x95, 0x1c, 0x48, 0xe3, 0x7a, 0xd0, 0x6b, 0x25 } };
    const GUID guid_cfg_info_max = { 0xd7a46e92, 0x3b18, 0x4c05, { 0xa9, 0x6d, 0x0e, 0x71, 0xf2, 0x84, 0xb3, 0x5c } };

    cfg_int_t<int32_t> g_cfg_info_x(guid_cfg_info_x, 0);
    cfg_int_t<int32_t> g_cfg_info_y(guid_cfg_info_y, 0);
    cfg_int_t<int32_t> g_cfg_info_w(guid_cfg_info_w, 0);
    cfg_int_t<int32_t> g_cfg_info_h(guid_cfg_info_h, 0);
    cfg_int_t<int32_t> g_cfg_info_max(guid_cfg_info_max, 0);

    // Moves/resizes a newly created window to the saved rectangle. Returns true when the
    // window should be shown maximized. Does nothing (the dialog stays centred) when no
    // size is saved or the saved position is no longer on any monitor.
    bool restore_info_window_placement(HWND wnd) {
        const int w = g_cfg_info_w.get_value(), h = g_cfg_info_h.get_value();
        if (w <= 0 || h <= 0) return false;
        const RECT rc = { g_cfg_info_x.get_value(), g_cfg_info_y.get_value(),
                          g_cfg_info_x.get_value() + w, g_cfg_info_y.get_value() + h };
        if (!::MonitorFromRect(&rc, MONITOR_DEFAULTTONULL)) return false;
        ::SetWindowPos(wnd, nullptr, rc.left, rc.top, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
        return g_cfg_info_max.get_value() != 0;
    }

    void save_info_window_placement(HWND wnd) {
        WINDOWPLACEMENT wp = {};
        wp.length = sizeof(wp);
        if (!::GetWindowPlacement(wnd, &wp)) return;
        const RECT& rc = wp.rcNormalPosition;
        if (rc.right <= rc.left || rc.bottom <= rc.top) return;
        g_cfg_info_x = rc.left;
        g_cfg_info_y = rc.top;
        g_cfg_info_w = rc.right - rc.left;
        g_cfg_info_h = rc.bottom - rc.top;
        g_cfg_info_max = (wp.showCmd == SW_SHOWMAXIMIZED) ? 1 : 0;
    }

    std::map<std::string, artist_info_dialog*> g_open;

    // A record read from the database and turned into display content. Both steps run on
    // the background thread (JSON parsing and highlighting are far too slow for the UI thread).
    struct info_load {
        std::mutex m;
        bool ready = false;
        std::wstring title;
        artist_content content;
    };

    // Hook that refreshes the Rich Edit when foobar2000 changes UI colors.
    class artist_info_dark_mode_hooks : public fb2k::CDarkModeHooks {
    public:
        std::function<void()> on_colors_changed;
        std::function<void()> on_fonts_changed;

    private:
        void ui_colors_changed() override {
            SetDark(fb2k::isDarkMode());

            if (on_colors_changed) {
                on_colors_changed();
            }
        }

        void ui_fonts_changed() override {
            if (on_fonts_changed) {
                on_fonts_changed();
            }
        }
    };

    class artist_info_dialog : public CDialogImpl<artist_info_dialog> {
    public:
        enum { IDD = IDD_MBDB_ARTIST_INFO };

        explicit artist_info_dialog(std::string mbid)
            : m_mbid(std::move(mbid)) {
        }

        void set_content(
            const std::wstring& title,
            const artist_content& content) {

            m_title = title;
            m_main = content.main;
            m_raw = content.raw;

            if (m_hWnd) {
                apply_content();
            }
        }

        void SetForegroundWindow() {
            if (m_hWnd) {
                ::SetForegroundWindow(m_hWnd);
            }
        }

        // Reads the record and builds its content off the UI thread; the window's timer
        // installs the result, so opening (or refreshing) never blocks the UI.
        void begin_load(const artist_list_item& item) {
            auto load = std::make_shared<info_load>();
            m_load = load;

            mbdb_run_async([load, item] {
                artist_record record;
                const bool have = mbdb_artist_get(item.mbid, record);

                const std::string& name =
                    (have && !record.name.empty()) ? record.name : item.name;

                std::wstring title = utf8_to_wide(name + " - MusicBrainz artist");
                artist_content content = build_content(item, have ? &record : nullptr);

                std::lock_guard<std::mutex> lock(load->m);
                load->title = std::move(title);
                load->content = std::move(content);
                load->ready = true;
                });

            if (m_hWnd) {
                SetTimer(kLoadTimerId, 50);
            }
        }

        BEGIN_MSG_MAP_EX(artist_info_dialog)
            MSG_WM_INITDIALOG(OnInitDialog)
            MSG_WM_SIZE(OnSize)
            MSG_WM_CLOSE(OnClose)
            MSG_WM_DESTROY(OnDestroy)
            MSG_WM_TIMER(OnTimer)

            COMMAND_ID_HANDLER_EX(IDCANCEL, OnCloseCommand)
            COMMAND_ID_HANDLER_EX(IDOK, OnCloseCommand)
            COMMAND_ID_HANDLER_EX(IDC_RAW_JSON, OnRawJson)

            NOTIFY_CODE_HANDLER_EX(EN_LINK, OnLink)
            END_MSG_MAP()

        void OnFinalMessage(HWND) override {
            delete this;
        }

    private:

        // --------------------------------------------------------- theme --------

        void update_theme() {
            const bool dark = fb2k::isDarkMode();
            const info_theme t = make_theme(dark);

            m_background_color = t.background;
            m_text_color = t.text;
            m_heading_color = t.heading;
            m_link_color = t.link;
            m_json_key_color = t.json_key;
            m_json_string_color = t.json_string;
            m_json_number_color = t.json_number;
            m_json_literal_color = t.json_literal;

            HWND edit = GetDlgItem(IDC_INFO_TEXT);

            if (!edit || !::IsWindow(edit)) {
                return;
            }

            // CDarkModeHooks themes the dialog and standard controls; RichEdit
            // needs its own theme request for a dark scrollbar.
            apply_rich_edit_scrollbar_theme(edit, dark);

            CHARRANGE selection{};

            ::SendMessage(
                edit,
                EM_EXGETSEL,
                0,
                reinterpret_cast<LPARAM>(&selection)
            );

            apply_content();

            ::SendMessage(
                edit,
                EM_EXSETSEL,
                0,
                reinterpret_cast<LPARAM>(&selection)
            );

            ::InvalidateRect(edit, nullptr, TRUE);
        }

        // --------------------------------------------------------- initialization

        BOOL OnInitDialog(CWindow, LPARAM) {
            m_dark.on_colors_changed = [this]() {
                if (m_hWnd && ::IsWindow(m_hWnd)) {
                    update_theme();
                }
                };


            m_dark.on_fonts_changed = [this]() {
                if (m_hWnd && ::IsWindow(m_hWnd)) {
                    update_theme(); // re-renders the text with the UI's new font
                }
                };

            m_dark.AddDialogWithControls(*this);

            CRect margin(0, 0, 6, 6);
            MapDialogRect(&margin);
            m_margin = margin.right;

            CRect button;

            ::GetWindowRect(GetDlgItem(IDCANCEL), &button);
            m_button_w = button.Width();
            m_button_h = button.Height();

            ::GetWindowRect(GetDlgItem(IDC_RAW_JSON), &button);
            m_raw_button_w = button.Width();
            m_raw_button_h = button.Height();

            HWND edit = GetDlgItem(IDC_INFO_TEXT);

            ::SendMessage(edit, EM_SETLIMITTEXT, 0x7FFFFFFE, 0);

            // Enable notifications for clickable hyperlinks.
            ::SendMessage(
                edit,
                EM_SETEVENTMASK,
                0,
                ::SendMessage(edit, EM_GETEVENTMASK, 0, 0) | ENM_LINK
            );
            install_wine_link_support(edit);

            update_theme();

            CRect client;
            GetClientRect(&client);

            layout(client.Width(), client.Height());

            // Assign focus explicitly so the dialog manager does not apply
            // its default RichEdit selection after this handler returns.
            ::SetFocus(edit);
            set_rich_selection(edit, 0, 0);

            // We assigned the initial focus and collapsed the selection.
            return FALSE;
        }

        // --------------------------------------------------------- formatting ----

        void apply_formatting(HWND edit, const rich_document& doc) {
            info_theme t = make_theme(fb2k::isDarkMode()); // carries the UI font
            t.background = m_background_color;
            t.text = m_text_color;
            t.heading = m_heading_color;
            t.link = m_link_color;
            t.json_key = m_json_key_color;
            t.json_string = m_json_string_color;
            t.json_number = m_json_number_color;
            t.json_literal = m_json_literal_color;

            format_document(edit, doc, t);
        }

        // --------------------------------------------------------- content -------

        void apply_content() {
            if (!m_hWnd || !::IsWindow(m_hWnd)) {
                return;
            }

            SetWindowText(m_title.c_str());

            HWND edit = GetDlgItem(IDC_INFO_TEXT);

            if (!edit || !::IsWindow(edit)) {
                return;
            }

            rich_document doc = m_main;

            if (m_show_raw && !m_raw.text.empty()) {
                doc.merge(m_raw);
            }

            ::SendMessage(edit, WM_SETREDRAW, FALSE, 0);

            // Clear existing content.
            set_rich_selection(edit, 0, -1);

            ::SendMessage(
                edit,
                EM_REPLACESEL,
                FALSE,
                reinterpret_cast<LPARAM>(L"")
            );

            // Insert the new UTF-16 text.
            if (!doc.text.empty()) {
                SETTEXTEX st{};
                st.flags = ST_DEFAULT;
                st.codepage = 1200;

                ::SendMessage(
                    edit,
                    EM_SETTEXTEX,
                    reinterpret_cast<WPARAM>(&st),
                    reinterpret_cast<LPARAM>(doc.text.c_str())
                );
            }

            ::SendMessage(
                edit,
                EM_SETBKGNDCOLOR,
                0,
                static_cast<LPARAM>(m_background_color)
            );

            apply_formatting(edit, doc);

            set_rich_selection(edit, 0, 0);
            ::SendMessage(edit, EM_SCROLLCARET, 0, 0);

            ::SetWindowText(
                GetDlgItem(IDC_RAW_JSON),
                m_show_raw ? L"Hide Raw JSON" : L"Show Raw JSON"
            );

            ::EnableWindow(
                GetDlgItem(IDC_RAW_JSON),
                !m_raw.text.empty()
            );

            ::SendMessage(edit, WM_SETREDRAW, TRUE, 0);
            ::InvalidateRect(edit, nullptr, TRUE);
        }

        // --------------------------------------------------------- layout --------

        void layout(int cx, int cy) {
            const int m = m_margin;

            const int button_top = cy - m - m_button_h;
            const int edit_bottom = button_top - m;

            ::MoveWindow(
                GetDlgItem(IDC_INFO_TEXT),
                m,
                m,
                (std::max)(0, cx - 2 * m),
                (std::max)(0, edit_bottom - m),
                TRUE
            );

            ::MoveWindow(
                GetDlgItem(IDCANCEL),
                cx - m - m_button_w,
                button_top,
                m_button_w,
                m_button_h,
                TRUE
            );

            ::MoveWindow(
                GetDlgItem(IDC_RAW_JSON),
                cx - m - m_button_w - m - m_raw_button_w,
                button_top,
                m_raw_button_w,
                m_raw_button_h,
                TRUE
            );
        }

        void OnSize(UINT, CSize size) {
            if (m_margin > 0) {
                layout(size.cx, size.cy);
            }
        }

        // --------------------------------------------------------- commands ------

        void OnRawJson(UINT, int, CWindow) {
            if (m_raw.text.empty()) return;

            m_show_raw = !m_show_raw;
            apply_content();
        }

        LRESULT OnLink(LPNMHDR hdr) {
            open_link(hdr);
            return 0;
        }

        void OnClose() {
            DestroyWindow();
        }

        void OnCloseCommand(UINT, int, CWindow) {
            DestroyWindow();
        }

        void OnTimer(UINT_PTR id) {
            if (id != kLoadTimerId || !m_load) {
                SetMsgHandled(FALSE);
                return;
            }

            std::wstring title;
            artist_content content;
            bool ready = false;

            {
                std::lock_guard<std::mutex> lock(m_load->m);

                if (m_load->ready) {
                    ready = true;
                    title = std::move(m_load->title);
                    content = std::move(m_load->content);
                }
            }

            if (!ready) {
                return;
            }

            KillTimer(kLoadTimerId);
            m_load.reset();
            set_content(title, content);
        }

        void OnDestroy() {
            save_info_window_placement(m_hWnd);
            KillTimer(kLoadTimerId);
            m_dark.on_colors_changed = {};
            m_dark.on_fonts_changed = {};

            modeless_dialog_manager::g_remove(m_hWnd);
            g_open.erase(m_mbid);

            SetMsgHandled(FALSE);
        }

        // --------------------------------------------------------- members -------

        const std::string m_mbid;

        std::wstring m_title;

        rich_document m_main;
        rich_document m_raw;
        std::shared_ptr<info_load> m_load;
        static constexpr UINT_PTR kLoadTimerId = 1;

        bool m_show_raw = false;

        int m_margin = 0;
        int m_button_w = 0;
        int m_button_h = 0;
        int m_raw_button_w = 0;
        int m_raw_button_h = 0;

        // Theme-dependent colors.
        COLORREF m_background_color = RGB(255, 255, 255);
        COLORREF m_text_color = RGB(35, 35, 35);
        COLORREF m_heading_color = RGB(50, 115, 190);
        COLORREF m_link_color = RGB(35, 115, 205);

        COLORREF m_json_key_color = RGB(40, 90, 170);
        COLORREF m_json_string_color = RGB(40, 125, 65);
        COLORREF m_json_number_color = RGB(150, 70, 160);
        COLORREF m_json_literal_color = RGB(175, 100, 35);

        artist_info_dark_mode_hooks m_dark;
    };

} // namespace

// Opaque content handle for the panel API (see artist_info_view.h).
struct mbdb_info_content {
    artist_content content;
};

// ------------------------------------------------------------- public API --

void mbdb_show_artist_info(const artist_list_item& item) {
    if (!load_richedit()) {
        return;
    }

    const auto existing = g_open.find(item.mbid);

    if (existing != g_open.end()) {
        artist_info_dialog* dlg = existing->second;

        dlg->begin_load(item); // refreshes in the background; the window keeps its content meanwhile

        if (dlg->IsIconic()) {
            dlg->ShowWindow(SW_RESTORE);
        }

        dlg->SetForegroundWindow();
        return;
    }

    auto* dlg = new artist_info_dialog(item.mbid);

    // Show the window straight away; the record is read and formatted on the background thread.
    artist_content loading;
    loading.main.plain("Loading artist information...\r\n");

    dlg->set_content(
        utf8_to_wide((item.name.empty() ? item.mbid : item.name) + " - MusicBrainz artist"),
        loading);

    if (!dlg->Create(core_api::get_main_window())) {
        delete dlg;
        return;
    }

    g_open[item.mbid] = dlg;

    modeless_dialog_manager::g_add(dlg->m_hWnd);

    const bool maximize = restore_info_window_placement(dlg->m_hWnd);

    dlg->begin_load(item);
    dlg->ShowWindow(maximize ? SW_SHOWMAXIMIZED : SW_SHOW);
}

// ------------------------------------------------------------- panel API ---
// Rich Edit rendering for the activity panel's "Now playing" tab (artist_info_view.h).

HWND mbdb_info_create_richedit(HWND parent) {
    if (!load_richedit()) return nullptr;

    HWND edit = ::CreateWindowExW(0, L"RICHEDIT50W", L"",
        WS_CHILD | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, // no native scrollbar: see the overlay scrollbar
        0, 0, 0, 0, parent, nullptr,
        reinterpret_cast<HINSTANCE>(::GetWindowLongPtrW(parent, GWLP_HINSTANCE)), nullptr);

    if (edit) {
        ::SendMessage(edit, EM_SETLIMITTEXT, 0x7FFFFFFE, 0);
        ::SendMessage(edit, EM_SETEVENTMASK, 0, ::SendMessage(edit, EM_GETEVENTMASK, 0, 0) | ENM_LINK);
        install_wine_link_support(edit);
    }

    return edit;
}

static void render_in_panel(HWND edit, const rich_document& doc, bool dark, COLORREF background, COLORREF text, HFONT font, COLORREF link) {
    info_theme t = make_theme(dark);
    if (font) t.font = describe_font(font); // the panel's own (host-defined) font
    if (background != CLR_INVALID) t.background = background; // follow the panel's own colours
    if (text != CLR_INVALID) t.text = text;
    if (link != CLR_INVALID) t.link = link; // the host's highlight colour

    apply_rich_edit_scrollbar_theme(edit, dark);
    set_document(edit, doc, t);
}

std::shared_ptr<const mbdb_info_content> mbdb_info_build(const artist_list_item& item, const artist_record* record) {
    auto result = std::make_shared<mbdb_info_content>();
    result->content = build_content(item, record); // pure data work: safe on any thread
    return result;
}

bool mbdb_info_has_raw(const mbdb_info_content& content) {
    return !content.content.raw.text.empty();
}

void mbdb_info_render(HWND edit, const mbdb_info_content& content, bool show_raw,
                      bool dark, COLORREF background, COLORREF text, HFONT font, COLORREF link) {
    if (!edit || !::IsWindow(edit)) return;

    rich_document doc = content.content.main;

    if (show_raw && !content.content.raw.text.empty()) {
        doc.merge(content.content.raw);
    }

    render_in_panel(edit, doc, dark, background, text, font, link);
}

void mbdb_info_render_message(HWND edit, const std::string& message, bool dark,
                              COLORREF background, COLORREF text, HFONT font, COLORREF link) {
    if (!edit || !::IsWindow(edit)) return;

    rich_document doc;
    doc.append(message);
    render_in_panel(edit, doc, dark, background, text, font, link);
}

std::wstring mbdb_info_get_link(LPNMHDR hdr) {
    return get_link_target(hdr);
}

void mbdb_info_open_link(LPNMHDR hdr) {
    if (hdr)
        open_link(hdr);
}
