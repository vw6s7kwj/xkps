// ============================================================================
//  ps4dl  -  PS4 package download manager  (single file)
// ----------------------------------------------------------------------------
//  Everything is in this one file, in dependency order:
//      util  -> term -> theme -> font -> net -> pkg -> qr -> ui -> main
//  No third-party libraries: plain C++11 + pthreads (the transfer runs on a
//  worker thread while the screen redraws at ~10 fps).
//
//  build:
//      g++ -std=c++17 -O2 -Wall -Wextra -pthread main.cpp -o ps4dl
//
//  IMPORTANT: Builds with C++11 or newer (std::filesystem is not used).
//
//  run:
//      ./ps4dl get <url|file> [target]        download, live screen
//      ./ps4dl demo                           animated screen, no network
//      ./ps4dl pkg info|list|extract <file.pkg> [dir]
//      ./ps4dl art [dir]                      export ICON0.PNG / PIC1.PNG
//      ./ps4dl theme                          print the palette
//      ./ps4dl banner <text>                  render text with the built-in font
//
//  optional assets/theme.json overrides the colours (env PS4DL_ASSETS=dir).
//  Set NO_COLOR=1 for a plain monochrome screen.
// ============================================================================
#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <netdb.h>
#include <netinet/in.h>
#include <sstream>
#include <string>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#ifndef PS4DL_CONSOLE
#include <sys/wait.h>
#endif
#include <system_error>
#include <thread>
#include <unistd.h>
#include <vector>
#include <csignal>
#include <mutex>

// PS4 (OpenOrbis targets FreeBSD)
#if defined(__FreeBSD__) || defined(PS4DL_PS4)
#define PS4DL_CONSOLE 1
#define SDL_MAIN_HANDLED
#include <SDL2/SDL.h>
#endif


// ===================== util.hpp ====================================================
// ============================================================================
//  util.hpp  -  small helpers shared by every part of the project
// ----------------------------------------------------------------------------
//  Header-only on purpose: these are tiny, hot, and used everywhere. Keeping
//  them inline avoids a separate translation unit for 40 lines of code.
// ============================================================================


namespace ps4dl {

// Small POSIX replacement for the parts of std::filesystem used here (C++11).
namespace fs {

class path {
public:
    path() {}
    path(const std::string& s) : s_(s) {}
    path(const char* s) : s_(s) {}
    const std::string& string() const { return s_; }
    operator const std::string&() const { return s_; }
    bool empty() const { return s_.empty(); }
    path filename() const {
        const size_t p = s_.find_last_of('/');
        return path(p == std::string::npos ? s_ : s_.substr(p + 1));
    }
    path parent_path() const {
        const size_t p = s_.find_last_of('/');
        if (p == std::string::npos) return path();
        return path(p == 0 ? std::string("/") : s_.substr(0, p));
    }
    path extension() const {
        const std::string n = filename().string();
        const size_t p = n.find_last_of('.');
        if (p == std::string::npos || p == 0 || n == "..") return path();
        return path(n.substr(p));
    }
    path stem() const {
        const std::string n = filename().string();
        return path(n.substr(0, n.size() - extension().string().size()));
    }
private:
    std::string s_;
};

inline path operator/(const path& a, const path& b) {
    if (a.empty() || (!b.empty() && b.string()[0] == '/')) return b;
    const std::string& s = a.string();
    return path(s[s.size() - 1] == '/' ? s + b.string() : s + "/" + b.string());
}

inline std::error_code last_error() { return std::error_code(errno, std::generic_category()); }

inline bool exists(const path& p) {
    struct stat st;
    return ::stat(p.string().c_str(), &st) == 0;
}
inline bool is_regular_file(const path& p, std::error_code&) {
    struct stat st;
    return ::stat(p.string().c_str(), &st) == 0 && S_ISREG(st.st_mode);
}
inline bool is_directory(const path& p, std::error_code&) {
    struct stat st;
    return ::stat(p.string().c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
inline uint64_t file_size(const path& p) {
    struct stat st;
    return ::stat(p.string().c_str(), &st) == 0 ? static_cast<uint64_t>(st.st_size) : 0;
}
inline path current_path(std::error_code& ec) {
    char buf[4096];
    ec.clear();
    if (!::getcwd(buf, sizeof(buf))) { ec = last_error(); return path(); }
    return path(buf);
}
inline path absolute(const path& p, std::error_code& ec) {
    ec.clear();
    if (!p.empty() && p.string()[0] == '/') return p;
    const path cwd = current_path(ec);
    return ec ? p : cwd / p;
}
inline path absolute(const path& p) { std::error_code ec; return absolute(p, ec); }
inline path canonical(const path& p, std::error_code& ec) { return absolute(p, ec); }

inline void create_directories(const path& p, std::error_code& ec) {
    ec.clear();
    const std::string& s = p.string();
    for (size_t i = 1; i <= s.size(); ++i) {
        if (i != s.size() && s[i] != '/') continue;
        const std::string part = s.substr(0, i);
        if (::mkdir(part.c_str(), 0777) != 0 && errno != EEXIST) { ec = last_error(); return; }
    }
    if (!is_directory(p, ec)) ec = std::make_error_code(std::errc::not_a_directory);
}

enum class copy_options { overwrite_existing };

inline void copy_file(const path& from, const path& to, copy_options, std::error_code& ec) {
    ec.clear();
    std::ifstream in(from.string(), std::ios::binary);
    std::ofstream out(to.string(), std::ios::binary | std::ios::trunc);
    if (!in || !out) { ec = std::make_error_code(std::errc::io_error); return; }
    char buf[65536];
    while (in) {
        in.read(buf, sizeof(buf));
        out.write(buf, in.gcount());
    }
    out.flush();
    if (in.bad() || !out) ec = std::make_error_code(std::errc::io_error);
}

}  // namespace fs

// --- time -------------------------------------------------------------------
inline uint64_t now_ms() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

inline void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// --- number formatting ------------------------------------------------------
inline std::string human_size(uint64_t bytes) {
    static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(bytes);
    int u = 0;
    while (v >= 1024.0 && u < 4) { v /= 1024.0; ++u; }
    char buf[48];
    if (u == 0)
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    else
        std::snprintf(buf, sizeof(buf), "%.2f %s", v, units[u]);
    return buf;
}

inline std::string human_speed(double bytes_per_sec) {
    if (bytes_per_sec <= 0.0) return "--";
    return human_size(static_cast<uint64_t>(bytes_per_sec)) + "/s";
}

inline std::string clock_str(double seconds) {
    if (seconds < 0 || seconds > 359999.0) return "--:--";
    const int total = static_cast<int>(seconds);
    const int h = total / 3600;
    const int m = (total % 3600) / 60;
    const int s = total % 60;
    char buf[16];
    if (h > 0) std::snprintf(buf, sizeof(buf), "%d:%02d:%02d", h, m, s);
    else       std::snprintf(buf, sizeof(buf), "%02d:%02d", m, s);
    return buf;
}

// --- string helpers ---------------------------------------------------------
inline std::string to_lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

inline std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))  s.pop_back();
    return s;
}

inline bool ends_with(const std::string& s, const std::string& tail) {
    return s.size() >= tail.size() && s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
}

// "http://host:81/a/b.pkg?x=1"  ->  "b.pkg"
inline std::string name_from_url(const std::string& url) {
    std::string path = url;
    const auto q = path.find('?');
    if (q != std::string::npos) path.erase(q);
    const auto hash = path.find('#');
    if (hash != std::string::npos) path.erase(hash);
    const auto slash = path.find_last_of('/');
    if (slash != std::string::npos) path = path.substr(slash + 1);
    if (path.empty() || path == "." || path == "..") path = "download.bin";
    // strip characters that are illegal in file names on any OS
    std::string safe;
    for (unsigned char c : path) {
        if (c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
            c == '>' || c == '|' || c == '\\' || c < 0x20)
            safe.push_back('_');
        else
            safe.push_back(static_cast<char>(c));
    }
    if (safe.size() > 120) safe.resize(120);
    return safe;
}

// Single-quote a string for /bin/sh.
inline std::string shell_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else           out += c;
    }
    out += "'";
    return out;
}

}  // namespace ps4dl

// ===================== term.hpp ====================================================
// ============================================================================
//  term.hpp  -  thin ANSI / terminal helpers
// ----------------------------------------------------------------------------
//  No ncurses, no dependencies: everything is plain escape codes plus one
//  ioctl() for the window size. Works on Linux, macOS and Windows 10+ (which
//  understands ANSI when VT processing is enabled by the host terminal).
// ============================================================================


namespace ps4dl {
namespace term {

struct Rgb {
    int r = 255, g = 255, b = 255;
    Rgb() {}
    Rgb(int red, int green, int blue) : r(red), g(green), b(blue) {}
};

inline bool supports_color() {
    const char* no = std::getenv("NO_COLOR");
    if (no && *no) return false;
    const char* t = std::getenv("TERM");
    if (t && std::string(t) == "dumb") return false;
    return isatty(STDOUT_FILENO) != 0;
}

// Graceful degradation: when colour is off every helper returns "" so the same
// drawing code produces a clean monochrome screen.
inline std::string fg(const Rgb& c) {
    if (!supports_color()) return "";
    char buf[24];
    std::snprintf(buf, sizeof(buf), "\x1b[38;2;%d;%d;%dm", c.r, c.g, c.b);
    return buf;
}

inline std::string bg(const Rgb& c) {
    if (!supports_color()) return "";
    char buf[24];
    std::snprintf(buf, sizeof(buf), "\x1b[48;2;%d;%d;%dm", c.r, c.g, c.b);
    return buf;
}

inline std::string reset()       { return supports_color() ? "\x1b[0m" : ""; }
inline std::string bold()        { return supports_color() ? "\x1b[1m" : ""; }
inline std::string dim()         { return supports_color() ? "\x1b[2m" : ""; }
inline std::string hide_cursor() { return "\x1b[?25l"; }
inline std::string show_cursor() { return "\x1b[?25h"; }
inline std::string clear()       { return "\x1b[2J\x1b[H"; }
inline std::string home()        { return "\x1b[H"; }
inline std::string clear_line()  { return "\x1b[2K"; }

inline int width() {
#if defined(TIOCGWINSZ) && !defined(PS4DL_CONSOLE)
    struct winsize ws {};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) return ws.ws_col;
#endif
    const char* cols = std::getenv("COLUMNS");
    if (cols && *cols) {
        const int v = std::atoi(cols);
        if (v > 0) return v;
    }
    return 100;
}

// Rows available for the screen (0 when the terminal does not report it).
inline int height() {
#if defined(TIOCGWINSZ) && !defined(PS4DL_CONSOLE)
    struct winsize ws {};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0) return ws.ws_row;
#endif
    const char* rows = std::getenv("LINES");
    if (rows && *rows) {
        const int v = std::atoi(rows);
        if (v > 0) return v;
    }
    return 0;
}

// Linear blend between two colours, t in [0,1].
inline Rgb mix(const Rgb& a, const Rgb& b, double t) {
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    return Rgb{static_cast<int>(a.r + (b.r - a.r) * t),
               static_cast<int>(a.g + (b.g - a.g) * t),
               static_cast<int>(a.b + (b.b - a.b) * t)};
}

}  // namespace term
}  // namespace ps4dl

// ===================== theme.hpp ===================================================
// ============================================================================
//  theme.hpp  -  colour palette loaded from assets/theme.json
// ----------------------------------------------------------------------------
//  Deliberately tiny JSON handling: the theme file is a flat object of
//  "key": "#rrggbb" pairs, so a full JSON parser would be overkill. Unknown
//  keys are ignored, missing keys fall back to the built-in palette, and a
//  malformed file simply yields the defaults (never a crash).
// ============================================================================



namespace ps4dl {

struct Theme {
    std::string name = "PS4 Deep Blue";

    term::Rgb bg{9, 13, 26};
    term::Rgb panel{17, 24, 46};
    term::Rgb border{38, 52, 92};
    term::Rgb accent{46, 125, 255};
    term::Rgb accent2{56, 214, 255};
    term::Rgb text{230, 236, 255};
    term::Rgb dim{120, 134, 170};
    term::Rgb ok{59, 224, 139};
    term::Rgb warn{255, 200, 87};
    term::Rgb err{255, 92, 122};
    term::Rgb bar_fill{46, 125, 255};
    term::Rgb bar_empty{26, 35, 62};

    // Load from a theme.json; on any problem returns the defaults above.
    static Theme load(const fs::path& file);

    // "#2e7dff" / "#2E7DFF" -> Rgb. Returns `fallback` when unparsable.
    static term::Rgb parse_hex(const std::string& s, const term::Rgb& fallback);
};

}  // namespace ps4dl

// ===================== theme.cpp ===================================================
// ============================================================================
//  theme.cpp  -  tiny theme.json reader
// ============================================================================


namespace ps4dl {

namespace theme_impl {

// Pull the value that follows "key" : "...." starting the search at `from`.
// Returns an empty string when the key is absent.
std::string find_string(const std::string& text, const std::string& key, size_t from = 0) {
    const std::string quoted = "\"" + key + "\"";
    const size_t k = text.find(quoted, from);
    if (k == std::string::npos) return "";
    size_t i = k + quoted.size();
    while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
    if (i >= text.size() || text[i] != ':') return "";
    ++i;
    while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
    if (i >= text.size() || text[i] != '"') return "";
    ++i;
    const size_t end = text.find('"', i);
    if (end == std::string::npos) return "";
    return text.substr(i, end - i);
}

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

}  // namespace
using namespace theme_impl;

term::Rgb Theme::parse_hex(const std::string& s, const term::Rgb& fallback) {
    std::string h = s;
    if (!h.empty() && h[0] == '#') h.erase(h.begin());
    if (h.size() != 6) return fallback;

    int v[6];
    for (size_t i = 0; i < 6; ++i) {
        v[i] = hex_digit(h[i]);
        if (v[i] < 0) return fallback;
    }
    return term::Rgb{v[0] * 16 + v[1], v[2] * 16 + v[3], v[4] * 16 + v[5]};
}

Theme Theme::load(const fs::path& file) {
    Theme t;
    std::ifstream in(file);
    if (!in) return t;

    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    if (text.empty()) return t;

    const std::string name = find_string(text, "name");
    if (!name.empty()) t.name = name;

    t.bg        = parse_hex(find_string(text, "bg"),         t.bg);
    t.panel     = parse_hex(find_string(text, "panel"),      t.panel);
    t.border    = parse_hex(find_string(text, "border"),     t.border);
    t.accent    = parse_hex(find_string(text, "accent"),     t.accent);
    t.accent2   = parse_hex(find_string(text, "accent2"),    t.accent2);
    t.text      = parse_hex(find_string(text, "text"),       t.text);
    t.dim       = parse_hex(find_string(text, "dim"),        t.dim);
    t.ok        = parse_hex(find_string(text, "ok"),         t.ok);
    t.warn      = parse_hex(find_string(text, "warn"),       t.warn);
    t.err       = parse_hex(find_string(text, "err"),        t.err);
    t.bar_fill  = parse_hex(find_string(text, "bar_fill"),   t.bar_fill);
    t.bar_empty = parse_hex(find_string(text, "bar_empty"),  t.bar_empty);

    return t;
}

}  // namespace ps4dl

// ===================== font5x7.hpp =================================================
// ============================================================================
//  font5x7.hpp  -  the bitmap font used for the big title on the download
//                  screen (and by `ps4dl banner` for testing)
// ----------------------------------------------------------------------------
//  Every glyph is 5 columns x 7 rows. '#' means "pixel on", '.' means off.
//  ui.cpp doubles each column horizontally (terminal cells are ~2x taller than
//  wide) so the banner does not look stretched.
//
//  Storing the glyphs as readable ASCII art instead of packed bytes costs a
//  few hundred bytes and makes adding/editing a letter trivial: just edit the
//  pattern below and rebuild.
// ============================================================================


namespace ps4dl {
namespace font5x7 {

constexpr int kCols = 5;
constexpr int kRows = 7;

struct Glyph {
    std::array<const char*, kRows> rows;
};

// clang-format off
inline const Glyph& lookup(char c) {
    static const Glyph unknown = {{".###.", "#...#", "...#.", "..#..", ".....", "..#..", "....."}};
    static const Glyph space   = {{".....", ".....", ".....", ".....", ".....", ".....", "....."}};

    static const Glyph A = {{".###.", "#...#", "#...#", "#####", "#...#", "#...#", "#...#"}};
    static const Glyph B = {{"####.", "#...#", "#...#", "####.", "#...#", "#...#", "####."}};
    static const Glyph C = {{".###.", "#...#", "#....", "#....", "#....", "#...#", ".###."}};
    static const Glyph D = {{"####.", "#...#", "#...#", "#...#", "#...#", "#...#", "####."}};
    static const Glyph E = {{"#####", "#....", "#....", "####.", "#....", "#....", "#####"}};
    static const Glyph F = {{"#####", "#....", "#....", "####.", "#....", "#....", "#...."}};
    static const Glyph G = {{".###.", "#...#", "#....", "#.###", "#...#", "#...#", ".###."}};
    static const Glyph H = {{"#...#", "#...#", "#...#", "#####", "#...#", "#...#", "#...#"}};
    static const Glyph I = {{"#####", "..#..", "..#..", "..#..", "..#..", "..#..", "#####"}};
    static const Glyph J = {{"..###", "...#.", "...#.", "...#.", "...#.", "#..#.", ".##.."}};
    static const Glyph K = {{"#...#", "#..#.", "#.#..", "##...", "#.#..", "#..#.", "#...#"}};
    static const Glyph L = {{"#....", "#....", "#....", "#....", "#....", "#....", "#####"}};
    static const Glyph M = {{"#...#", "##.##", "#.#.#", "#...#", "#...#", "#...#", "#...#"}};
    static const Glyph N = {{"#...#", "##..#", "#.#.#", "#..##", "#...#", "#...#", "#...#"}};
    static const Glyph O = {{".###.", "#...#", "#...#", "#...#", "#...#", "#...#", ".###."}};
    static const Glyph P = {{"####.", "#...#", "#...#", "####.", "#....", "#....", "#...."}};
    static const Glyph Q = {{".###.", "#...#", "#...#", "#...#", "#.#.#", "#..#.", ".##.#"}};
    static const Glyph R = {{"####.", "#...#", "#...#", "####.", "#.#..", "#..#.", "#...#"}};
    static const Glyph S = {{".####", "#....", "#....", ".###.", "....#", "....#", "####."}};
    static const Glyph T = {{"#####", "..#..", "..#..", "..#..", "..#..", "..#..", "..#.."}};
    static const Glyph U = {{"#...#", "#...#", "#...#", "#...#", "#...#", "#...#", ".###."}};
    static const Glyph V = {{"#...#", "#...#", "#...#", "#...#", "#...#", ".#.#.", "..#.."}};
    static const Glyph W = {{"#...#", "#...#", "#...#", "#.#.#", "#.#.#", "##.##", "#...#"}};
    static const Glyph X = {{"#...#", "#...#", ".#.#.", "..#..", ".#.#.", "#...#", "#...#"}};
    static const Glyph Y = {{"#...#", "#...#", ".#.#.", "..#..", "..#..", "..#..", "..#.."}};
    static const Glyph Z = {{"#####", "....#", "...#.", "..#..", ".#...", "#....", "#####"}};

    static const Glyph n0 = {{".###.", "#...#", "#..##", "#.#.#", "##..#", "#...#", ".###."}};
    static const Glyph n1 = {{"..#..", ".##..", "..#..", "..#..", "..#..", "..#..", "#####"}};
    static const Glyph n2 = {{".###.", "#...#", "....#", "...#.", "..#..", ".#...", "#####"}};
    static const Glyph n3 = {{"#####", "...#.", "..#..", "...#.", "....#", "#...#", ".###."}};
    static const Glyph n4 = {{"...#.", "..##.", ".#.#.", "#..#.", "#####", "...#.", "...#."}};
    static const Glyph n5 = {{"#####", "#....", "####.", "....#", "....#", "#...#", ".###."}};
    static const Glyph n6 = {{"..##.", ".#...", "#....", "####.", "#...#", "#...#", ".###."}};
    static const Glyph n7 = {{"#####", "....#", "...#.", "..#..", ".#...", ".#...", ".#..."}};
    static const Glyph n8 = {{".###.", "#...#", "#...#", ".###.", "#...#", "#...#", ".###."}};
    static const Glyph n9 = {{".###.", "#...#", "#...#", ".####", "....#", "...#.", ".##.."}};

    static const Glyph dot    = {{".....", ".....", ".....", ".....", ".....", ".##..", ".##.."}};
    static const Glyph colon  = {{".....", ".##..", ".##..", ".....", ".##..", ".##..", "....."}};
    static const Glyph dash   = {{".....", ".....", ".....", "#####", ".....", ".....", "....."}};
    static const Glyph slash  = {{"....#", "....#", "...#.", "..#..", ".#...", "#....", "#...."}};
    static const Glyph plus   = {{".....", "..#..", "..#..", "#####", "..#..", "..#..", "....."}};
    static const Glyph bang   = {{"..#..", "..#..", "..#..", "..#..", "..#..", ".....", "..#.."}};
    static const Glyph hash   = {{".#.#.", ".#.#.", "#####", ".#.#.", "#####", ".#.#.", ".#.#."}};
    static const Glyph lparen = {{"...#.", "..#..", ".#...", ".#...", ".#...", "..#..", "...#."}};
    static const Glyph rparen = {{".#...", "..#..", "...#.", "...#.", "...#.", "..#..", ".#..."}};
    static const Glyph under  = {{".....", ".....", ".....", ".....", ".....", ".....", "#####"}};

    switch (c) {
        case ' ': return space;
        case 'A': return A; case 'B': return B; case 'C': return C; case 'D': return D;
        case 'E': return E; case 'F': return F; case 'G': return G; case 'H': return H;
        case 'I': return I; case 'J': return J; case 'K': return K; case 'L': return L;
        case 'M': return M; case 'N': return N; case 'O': return O; case 'P': return P;
        case 'Q': return Q; case 'R': return R; case 'S': return S; case 'T': return T;
        case 'U': return U; case 'V': return V; case 'W': return W; case 'X': return X;
        case 'Y': return Y; case 'Z': return Z;
        case '0': return n0; case '1': return n1; case '2': return n2; case '3': return n3;
        case '4': return n4; case '5': return n5; case '6': return n6; case '7': return n7;
        case '8': return n8; case '9': return n9;
        case '.': return dot;   case ':': return colon; case '-': return dash;
        case '/': return slash; case '+': return plus;  case '!': return bang;
        case '#': return hash;  case '(': return lparen; case ')': return rparen;
        case '_': return under;
        case '%': { static const Glyph g = {{"##..#", "##..#", "...#.", "..#..", ".#...", "#..##", "#..##"}}; return g; }
        case '@': { static const Glyph g = {{".###.", "#...#", "#.###", "#.#.#", "#.###", "#....", ".###."}}; return g; }
        default:  return unknown;
    }
}
// clang-format on

// Render `text` into kRows strings of '#' and '.', one char per pixel column,
// glyphs separated by a single blank column.
inline std::vector<std::string> render(const std::string& text, bool wide) {
    const int gap = 1;
    const int cell = wide ? 2 : 1;

    std::vector<std::string> out(kRows);
    for (char ch : text) {
        const Glyph& g = lookup(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
        for (int r = 0; r < kRows; ++r) {
            for (int c = 0; c < kCols; ++c) {
                const bool on = g.rows[r][c] == '#';
                out[static_cast<size_t>(r)] += std::string(cell, on ? '#' : '.');
            }
            out[static_cast<size_t>(r)] += std::string(gap * cell, '.');
        }
    }
    return out;
}

}  // namespace font5x7
}  // namespace ps4dl

// ===================== net.hpp =====================================================
// ============================================================================
//  net.hpp  -  resumable downloader
// ----------------------------------------------------------------------------
//  Supports:
//    * http://   native sockets, HTTP/1.1, redirects, chunked transfer,
//                byte-range resume from an existing .part file
//    * https://  delegated to curl (a hand-written TLS client is out of scope
//                for a dependency-free tool); progress is measured from the
//                growing .part file
//    * file://   plain local copy (handy for offline demos and tests)
//
//  The caller gets a progress callback and can abort through an atomic flag.
//  Partial data is never thrown away: it stays in "<target>.part" so the next
//  run continues where the previous one stopped.
// ============================================================================


namespace ps4dl {

struct Progress {
    uint64_t done  = 0;
    uint64_t total = 0;   // 0 == unknown
    double   speed = 0;   // bytes / second
};

using ProgressFn = std::function<void(const Progress&)>;

struct DownloadResult {
    bool        ok        = false;
    bool        cancelled = false;
    bool        resumed   = false;
    uint64_t    bytes     = 0;
    std::string err;
};

// Blocking. `outPath` is the final file name; partial data lives in
// outPath + ".part" until the transfer completes.
DownloadResult download(const std::string& url,
                        const std::string& outPath,
                        const ProgressFn&  onProgress,
                        std::atomic<bool>* cancel);

}  // namespace ps4dl

// ===================== net.cpp =====================================================
// ============================================================================
//  net.cpp  -  resumable downloader (http / https-via-curl / file)
// ============================================================================




namespace ps4dl {
namespace net_impl {

// ---------------------------------------------------------------------------
//  small helpers
// ---------------------------------------------------------------------------
struct Url {
    std::string scheme;
    std::string host;
    std::string path = "/";
    int         port = 80;
};

bool parse_url(const std::string& url, Url& out, std::string& err) {
    const auto p = url.find("://");
    if (p == std::string::npos) { err = "not a URL: " + url; return false; }

    out.scheme = to_lower(url.substr(0, p));
    std::string rest = url.substr(p + 3);

    const auto slash = rest.find('/');
    std::string hostport = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    out.path = (slash == std::string::npos) ? "/" : rest.substr(slash);
    if (out.path.empty()) out.path = "/";

    const auto at = hostport.rfind('@');          // strip user:pass@
    if (at != std::string::npos) hostport = hostport.substr(at + 1);

    const auto colon = hostport.rfind(':');
    if (colon != std::string::npos && hostport.find(']') == std::string::npos) {
        out.host = hostport.substr(0, colon);
        out.port = std::atoi(hostport.c_str() + colon + 1);
    } else {
        out.host = hostport;
    }

    if (out.host.empty()) { err = "URL has no host"; return false; }
    if (out.port <= 0) out.port = (out.scheme == "https") ? 443 : 80;
    return true;
}

uint64_t file_size(const std::string& path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) return 0;
    return static_cast<uint64_t>(st.st_size);
}

std::string lower(std::string s) { return to_lower(std::move(s)); }

// Finds a header value; the header block uses CRLF line endings.
std::string header_value(const std::string& head, const std::string& name) {
    std::string lowered = lower(head);
    const std::string needle = "\r\n" + to_lower(name) + ":";
    size_t pos = lowered.find(needle);
    if (pos == std::string::npos) {
        const std::string alt = to_lower(name) + ":";
        if (lowered.rfind(alt, 0) != 0) return "";
        lowered.insert(0, "\r\n");
        pos = 0;
    }
    pos += needle.size();
    const size_t eol = lowered.find("\r\n", pos);
    const std::string v = head.substr(pos, eol == std::string::npos ? std::string::npos : eol - pos);
    return trim(v);
}

bool write_all(FILE* f, const char* data, size_t n) {
    return std::fwrite(data, 1, n, f) == n;
}

// ---------------------------------------------------------------------------
//  progress bookkeeping (shared by every transport)
// ---------------------------------------------------------------------------
class Reporter {
public:
    Reporter(const ProgressFn& cb, uint64_t start, uint64_t total)
        : cb_(cb), done_(start), total_(total), last_ms_(now_ms()), last_bytes_(start) {}

    void update(uint64_t done) {
        done_ = done;
        const uint64_t t = now_ms();
        if (t - last_ms_ >= 120) {
            const double dt = static_cast<double>(t - last_ms_) / 1000.0;
            const double inst = static_cast<double>(done - last_bytes_) / (dt > 0 ? dt : 1.0);
            speed_ = speed_ <= 0.0 ? inst : speed_ * 0.65 + inst * 0.35;
            last_ms_ = t;
            last_bytes_ = done;
            emit();
        }
    }

    void emit() {
        if (!cb_) return;
        Progress p;
        p.done  = done_;
        p.total = total_;
        p.speed = speed_;
        cb_(p);
    }

private:
    const ProgressFn& cb_;
    uint64_t done_ = 0;
    uint64_t total_ = 0;
    uint64_t last_ms_ = 0;
    uint64_t last_bytes_ = 0;
    double   speed_ = 0.0;
};

// ---------------------------------------------------------------------------
//  HTTP
// ---------------------------------------------------------------------------
int tcp_connect(const Url& u, std::string& err) {
    struct addrinfo hints {};
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    char port[16];
    std::snprintf(port, sizeof(port), "%d", u.port);

    struct addrinfo* res = nullptr;
    const int gai = ::getaddrinfo(u.host.c_str(), port, &hints, &res);
    if (gai != 0) { err = std::string("DNS lookup failed: ") + gai_strerror(gai); return -1; }

    int fd = -1;
    for (struct addrinfo* ai = res; ai; ai = ai->ai_next) {
        fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        if (::connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);

    if (fd < 0) { err = "cannot connect to " + u.host + ":" + port; return -1; }

    struct timeval tv {};
    tv.tv_sec = 30;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    return fd;
}

// Read until the CRLFCRLF that terminates the response head.
bool read_head(int fd, std::string& head, std::string& body_prefix, std::string& err) {
    char buf[4096];
    while (head.find("\r\n\r\n") == std::string::npos) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) { err = "connection closed while reading response head"; return false; }
        head.append(buf, static_cast<size_t>(n));
        if (head.size() > 256 * 1024) { err = "response head too large"; return false; }
    }
    const size_t split = head.find("\r\n\r\n") + 4;
    body_prefix = head.substr(split);
    head.resize(split);
    return true;
}

std::string host_header(const Url& u) {
    const bool default_port = (u.scheme == "http" && u.port == 80) ||
                              (u.scheme == "https" && u.port == 443);
    return u.host + (default_port ? "" : ":" + std::to_string(u.port));
}

std::string resolve_location(const Url& base, const std::string& loc) {
    if (loc.rfind("http://", 0) == 0 || loc.rfind("https://", 0) == 0) return loc;
    if (loc.rfind("//", 0) == 0) return base.scheme + ":" + loc;
    if (loc.rfind("/", 0) == 0)  return base.scheme + "://" + host_header(base) + loc;

    std::string dir = base.path;
    const auto slash = dir.find_last_of('/');
    if (slash != std::string::npos) dir = dir.substr(0, slash + 1);
    return base.scheme + "://" + host_header(base) + dir + loc;
}

DownloadResult http_get(const std::string& url,
                        const std::string& outPath,
                        const ProgressFn& cb,
                        std::atomic<bool>* cancel,
                        int redirects_left);

// ---------------------------------------------------------------------------
//  body transfer (plain or chunked) -> "<out>.part"
// ---------------------------------------------------------------------------
DownloadResult transfer_body(int fd,
                             const std::string& body_prefix,
                             bool chunked,
                             const std::string& part,
                             uint64_t resume_from,
                             uint64_t total,
                             Reporter& rep,
                             std::atomic<bool>* cancel) {
    DownloadResult res;

    FILE* f = std::fopen(part.c_str(), resume_from > 0 ? "r+b" : "wb");
    if (!f) { res.err = "cannot open " + part; return res; }
    if (resume_from > 0 && ::fseeko(f, static_cast<off_t>(resume_from), SEEK_SET) != 0) {
        std::fclose(f);
        res.err = "cannot seek inside " + part;
        return res;
    }

    uint64_t done = resume_from;
    bool     ok   = true;

    auto push = [&](const char* data, size_t n) -> bool {
        if (!write_all(f, data, n)) return false;
        done += n;
        rep.update(done);
        return true;
    };

    if (!chunked) {
        if (!body_prefix.empty() && !push(body_prefix.data(), body_prefix.size())) {
            std::fclose(f);
            res.err = "write error (disk full?)";
            return res;
        }

        std::vector<char> buf(256 * 1024);
        while (ok) {
            if (cancel && cancel->load()) { res.cancelled = true; ok = false; break; }
            const ssize_t n = ::recv(fd, buf.data(), buf.size(), 0);
            if (n == 0) break;
            if (n < 0) {
                res.err = (errno == EAGAIN || errno == EWOULDBLOCK)
                              ? "network timeout"
                              : std::string("read error: ") + std::strerror(errno);
                ok = false;
                break;
            }
            if (!push(buf.data(), static_cast<size_t>(n))) {
                res.err = "write error (disk full?)";
                ok = false;
                break;
            }
        }
    } else {
        // chunked transfer: "<hex size>\r\n<data>\r\n" ... "0\r\n\r\n"
        std::string pend = body_prefix;
        auto fill = [&](size_t need) -> bool {
            char buf[65536];
            while (pend.size() < need) {
                if (cancel && cancel->load()) { res.cancelled = true; return false; }
                const ssize_t r = ::recv(fd, buf, sizeof(buf), 0);
                if (r <= 0) return false;
                pend.append(buf, static_cast<size_t>(r));
            }
            return true;
        };

        while (ok) {
            size_t eol = pend.find("\r\n");
            while (eol == std::string::npos) {
                if (!fill(pend.size() + 2)) { res.err = "bad chunk header"; ok = false; break; }
                eol = pend.find("\r\n");
            }
            if (!ok) break;

            const std::string hex = pend.substr(0, eol);
            const auto chunk = static_cast<uint64_t>(std::strtoull(hex.c_str(), nullptr, 16));
            pend.erase(0, eol + 2);

            if (chunk == 0) break;                       // last chunk
            if (!fill(static_cast<size_t>(chunk) + 2)) { res.err = "connection closed inside chunk"; ok = false; break; }
            if (!push(pend.data(), static_cast<size_t>(chunk))) { res.err = "write error (disk full?)"; ok = false; break; }
            pend.erase(0, static_cast<size_t>(chunk) + 2);   // data + CRLF
        }
    }

    std::fclose(f);
    if (!ok) return res;

    if (total > 0 && done != total) {
        res.err = "incomplete download (" + std::to_string(done) + " of " +
                  std::to_string(total) + " bytes)";
        return res;
    }

    res.ok    = true;
    res.bytes = done;
    return res;
}

// ---------------------------------------------------------------------------
//  HTTP GET with resume + redirects
// ---------------------------------------------------------------------------
DownloadResult http_get(const std::string& url,
                        const std::string& outPath,
                        const ProgressFn& cb,
                        std::atomic<bool>* cancel,
                        int redirects_left) {
    DownloadResult res;

    Url u;
    std::string err;
    if (!parse_url(url, u, err)) { res.err = err; return res; }
    if (u.scheme != "http") { res.err = "http_get called with scheme " + u.scheme; return res; }

    const std::string part = outPath + ".part";
    const uint64_t existing = file_size(part);
    res.resumed = existing > 0;

    const int fd = tcp_connect(u, err);
    if (fd < 0) { res.err = err; return res; }

    std::string request;
    request += "GET " + u.path + " HTTP/1.1\r\n";
    request += "Host: " + host_header(u) + "\r\n";
    request += "User-Agent: ps4dl/1.0 (PS4 download manager)\r\n";
    request += "Accept: */*\r\n";
    request += "Accept-Encoding: identity\r\n";
    request += "Connection: close\r\n";
    if (existing > 0) request += "Range: bytes=" + std::to_string(existing) + "-\r\n";
    request += "\r\n";

    if (::send(fd, request.data(), request.size(), 0) < 0) {
        ::close(fd);
        res.err = std::string("cannot send request: ") + std::strerror(errno);
        return res;
    }

    std::string head, prefix;
    if (!read_head(fd, head, prefix, err)) { ::close(fd); res.err = err; return res; }

    const size_t sp1 = head.find(' ');
    const int status = (sp1 == std::string::npos) ? 0 : std::atoi(head.c_str() + sp1 + 1);

    if (status == 301 || status == 302 || status == 303 || status == 307 || status == 308) {
        ::close(fd);
        if (redirects_left <= 0) { res.err = "too many redirects"; return res; }
        const std::string loc = header_value(head, "Location");
        if (loc.empty()) { res.err = "redirect without Location header"; return res; }
        return http_get(resolve_location(u, loc), outPath, cb, cancel, redirects_left - 1);
    }

    if (status == 416 && existing > 0) {          // .part no longer matches
        ::close(fd);
        std::remove(part.c_str());
        return http_get(url, outPath, cb, cancel, redirects_left);
    }

    if (status != 200 && status != 206) {
        ::close(fd);
        res.err = "HTTP " + std::to_string(status) + " for " + url;
        return res;
    }

    const uint64_t resume_from = (status == 200 && existing > 0) ? 0 : existing;

    uint64_t total = 0;
    const std::string clen = header_value(head, "Content-Length");
    if (!clen.empty()) total = std::strtoull(clen.c_str(), nullptr, 10) + resume_from;
    if (status == 206) {
        const std::string cr = header_value(head, "Content-Range");   // "bytes 0-99/1000"
        const auto slash = cr.find('/');
        if (slash != std::string::npos) {
            const std::string tot = trim(cr.substr(slash + 1));
            if (tot != "*" && !tot.empty()) total = std::strtoull(tot.c_str(), nullptr, 10);
        }
    }

    const bool chunked =
        to_lower(header_value(head, "Transfer-Encoding")).find("chunked") != std::string::npos;

    Reporter rep(cb, resume_from, total);
    rep.emit();

    const DownloadResult body = transfer_body(fd, prefix, chunked, part, resume_from, total, rep, cancel);
    ::close(fd);

    if (!body.ok) {
        res.err       = body.err;
        res.cancelled = body.cancelled;
        res.bytes     = file_size(part);
        return res;
    }

    res.bytes   = body.bytes;
    res.resumed = existing > 0;

    std::remove(outPath.c_str());
    if (std::rename(part.c_str(), outPath.c_str()) != 0) {
        res.err = "cannot move the finished .part into place";
        return res;
    }
    res.ok = true;
    return res;
}

// ---------------------------------------------------------------------------
//  HTTPS through curl  (fork + poll so we still get live progress)
// ---------------------------------------------------------------------------
#ifndef PS4DL_CONSOLE
uint64_t curl_probe_total(const std::string& url) {
    const std::string cmd = "curl -sIL --max-time 20 " + shell_quote(url) + " 2>/dev/null";
    FILE* p = ::popen(cmd.c_str(), "r");
    if (!p) return 0;

    uint64_t total = 0;
    char line[1024];
    while (std::fgets(line, sizeof(line), p)) {
        const std::string s = to_lower(line);
        if (s.rfind("content-length:", 0) == 0) {
            total = std::strtoull(trim(s.substr(15)).c_str(), nullptr, 10);
        }
    }
    ::pclose(p);
    return total;
}

DownloadResult curl_download(const std::string& url,
                             const std::string& outPath,
                             const ProgressFn& cb,
                             std::atomic<bool>* cancel) {
    DownloadResult res;
    const std::string part = outPath + ".part";
    const uint64_t existing = file_size(part);
    res.resumed = existing > 0;

    const uint64_t total = curl_probe_total(url);
    Reporter rep(cb, existing, total);
    rep.emit();

    const pid_t pid = ::fork();
    if (pid < 0) { res.err = "fork failed"; return res; }

    if (pid == 0) {
        // "-C -" tells curl to continue from whatever .part already holds
        ::execlp("curl", "curl", "-L", "-C", "-", "--fail", "--silent", "--show-error",
                 "-o", part.c_str(), url.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }

    int status = 0;
    for (;;) {
        const pid_t w = ::waitpid(pid, &status, WNOHANG);
        if (w == pid) break;
        if (cancel && cancel->load()) {
            ::kill(pid, SIGTERM);
            ::waitpid(pid, &status, 0);
            res.cancelled = true;
            res.err   = "cancelled";
            res.bytes = file_size(part);
            return res;
        }
        rep.update(file_size(part));
        sleep_ms(100);
    }
    rep.update(file_size(part));

    const int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    if (code != 0) {
        res.err   = (code == 127) ? "curl is not installed (needed for https://)"
                                  : "curl exited with code " + std::to_string(code);
        res.bytes = file_size(part);
        return res;
    }

    std::remove(outPath.c_str());
    if (std::rename(part.c_str(), outPath.c_str()) != 0) {
        res.err = "cannot move the finished .part into place";
        return res;
    }
    res.ok    = true;
    res.bytes = file_size(outPath);
    return res;
}

#else
DownloadResult curl_download(const std::string&, const std::string&,
                             const ProgressFn&, std::atomic<bool>*) {
    DownloadResult res;
    res.err = "https:// is not supported on PS4 (use http://)";
    return res;
}
#endif

// ---------------------------------------------------------------------------
//  file:// and bare local paths
// ---------------------------------------------------------------------------
DownloadResult local_copy(const std::string& src,
                          const std::string& outPath,
                          const ProgressFn& cb,
                          std::atomic<bool>* cancel) {
    DownloadResult res;
    std::ifstream in(src, std::ios::binary);
    if (!in) { res.err = "cannot open source file: " + src; return res; }

    in.seekg(0, std::ios::end);
    const auto end_pos = in.tellg();
    const uint64_t total = (end_pos > 0) ? static_cast<uint64_t>(end_pos) : 0;
    in.seekg(0, std::ios::beg);

    // Same contract as the network paths: work on "<target>.part" and only
    // move it into place once the copy finished, so an interrupted copy is
    // never mistaken for a complete file.
    const std::string part = outPath + ".part";
    std::ofstream out(part, std::ios::binary | std::ios::trunc);
    if (!out) { res.err = "cannot create " + part; return res; }

    Reporter rep(cb, 0, total);
    rep.emit();

    std::vector<char> buf(1024 * 1024);
    uint64_t done = 0;
    while (in) {
        if (cancel && cancel->load()) {
            res.cancelled = true;
            res.err = "cancelled";
            return res;
        }
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const auto n = static_cast<uint64_t>(in.gcount());
        if (n == 0) break;
        out.write(buf.data(), static_cast<std::streamsize>(n));
        done += n;
        rep.update(done);
        sleep_ms(120);   // keeps the progress screen readable on fast disks
    }
    out.close();

    std::remove(outPath.c_str());
    if (std::rename(part.c_str(), outPath.c_str()) != 0) {
        res.err = "cannot move the finished .part into place";
        return res;
    }

    res.ok    = true;
    res.bytes = done;
    return res;
}

}  // namespace
using namespace net_impl;

// ---------------------------------------------------------------------------
//  public entry point
// ---------------------------------------------------------------------------
DownloadResult download(const std::string& url,
                        const std::string& outPath,
                        const ProgressFn& cb,
                        std::atomic<bool>* cancel) {
    std::string scheme = "file";
    const auto p = url.find("://");
    if (p != std::string::npos) scheme = to_lower(url.substr(0, p));

    if (scheme == "http")  return http_get(url, outPath, cb, cancel, 5);
    if (scheme == "https") return curl_download(url, outPath, cb, cancel);

    std::string src = url;
    if (p != std::string::npos) src = url.substr(p + 3);   // file://path
    if (src.rfind("//", 0) == 0) src = src.substr(2);      // file:///abs -> /abs
    return local_copy(src, outPath, cb, cancel);
}

}  // namespace ps4dl

// ===================== pkg.hpp =====================================================
// ============================================================================
//  pkg.hpp  -  PS4 PKG reader (inspect / list / extract)
// ----------------------------------------------------------------------------
//  The container is simple enough to read with nothing but an ifstream:
//
//    header (0x100 bytes, BIG-ENDIAN)
//      0x00 u32 magic 0x7F434E54 (".CNT")   0x04 u32 pkg_type
//      0x0C u32 file_count                  0x10 u32 entry_count
//      0x18 u32 entry_table_offset          0x1C u32 entry_data_size
//      0x20 u64 body_offset                 0x28 u64 body_size
//      0x30 u64 content_offset              0x38 u64 content_size
//      0x40 char content_id[36]             0x70 u32 drm_type
//      0x74 u32 content_type                0x78 u32 content_flags
//
//    entry table at entry_table_offset, entry_count * 0x20 bytes
//      0x00 u32 id            0x04 u32 name_offset (0xFFFFFFFF = none)
//      0x08 u32 flags1        0x0C u32 flags2
//      0x10 u32 offset        0x14 u32 size
//      0x18 u64 reserved
//
//    names: name_base = table_offset + entry_count*0x20, then +name_offset
//
//  Everything is streamed: the tool never loads the whole package into RAM,
//  so a 40 GB package costs a few hundred kilobytes.
// ============================================================================



namespace ps4dl {
namespace pkg {

constexpr uint32_t kMagic     = 0x7F434E54u;   // ".CNT"
constexpr uint32_t kEntrySize = 0x20u;
constexpr uint32_t kNoName    = 0xFFFFFFFFu;

struct Entry {
    uint32_t    id     = 0;
    uint32_t    flags1 = 0;
    uint32_t    flags2 = 0;
    uint32_t    offset = 0;
    uint32_t    size   = 0;
    std::string name;
};

struct Header {
    uint32_t type          = 0;
    uint32_t fileCount     = 0;
    uint32_t entryCount    = 0;
    uint16_t scEntryCount  = 0;
    uint16_t entryCount2   = 0;
    uint32_t tableOffset   = 0;
    uint32_t entryDataSize = 0;
    uint64_t bodyOffset    = 0;
    uint64_t bodySize      = 0;
    uint64_t contentOffset = 0;
    uint64_t contentSize   = 0;
    std::string contentId;
    uint32_t drmType       = 0;
    uint32_t contentType   = 0;
    uint32_t contentFlags  = 0;
    uint32_t promoteSize   = 0;
    uint32_t versionDate   = 0;
    uint32_t versionHash   = 0;
};

class Package {
public:
    bool load(const fs::path& file, std::string& err);

    const Header&             header()  const { return hdr_; }
    const std::vector<Entry>& entries() const { return ents_; }
    uint64_t                  size()    const { return size_; }

    // Reads exactly `n` bytes at `off`; false when the range does not fit.
    bool read_at(uint64_t off, void* buf, size_t n) const;

private:
    bool parse_header(std::string& err);
    bool parse_entries(std::string& err);

    mutable std::ifstream in_;
    uint64_t              size_ = 0;
    Header                hdr_;
    std::vector<Entry>    ents_;
};

// Best-effort extension from the first bytes of an entry.
std::string guess_ext(const Package& pkg, const Entry& e);

void print_info(const Package& pkg, const fs::path& file);
void print_list(const Package& pkg);
bool extract_all(const Package& pkg, const fs::path& outDir, std::string& err);

}  // namespace pkg
}  // namespace ps4dl

// ===================== pkg.cpp =====================================================
// ============================================================================
//  pkg.cpp  -  PS4 PKG reader implementation
// ============================================================================


namespace ps4dl {
namespace pkg {

namespace {

uint16_t be16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8)  |  static_cast<uint32_t>(p[3]);
}

uint64_t be64(const uint8_t* p) {
    return (static_cast<uint64_t>(be32(p)) << 32) | be32(p + 4);
}

std::string hex32(uint32_t v) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08X", v);
    return buf;
}

// A name is accepted only when it is plausible printable UTF-8 text: some
// packages store zeroes / random bytes where the name should be.
bool printable_text(const std::string& s) {
    if (s.empty() || s.size() > 200) return false;
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x20 || c == 0x7F) return false;
        if (c < 0x80) { ++i; continue; }

        size_t extra = 0;
        if      ((c & 0xE0) == 0xC0) extra = 1;
        else if ((c & 0xF0) == 0xE0) extra = 2;
        else if ((c & 0xF8) == 0xF0) extra = 3;
        else return false;

        if (i + extra >= s.size()) return false;
        for (size_t k = 1; k <= extra; ++k)
            if ((static_cast<unsigned char>(s[i + k]) & 0xC0) != 0x80) return false;
        i += extra + 1;
    }
    return true;
}

// Filesystem-safe name: no separators, no control characters, no leading dots.
std::string sanitize(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (unsigned char c : in) {
        if (c < 0x20 || c == 0x7F) continue;
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
            c == '"' || c == '<' || c == '>' || c == '|')
            out.push_back('_');
        else
            out.push_back(static_cast<char>(c));
    }
    while (!out.empty() && (out.front() == '.' || out.front() == ' ')) out.erase(out.begin());
    while (!out.empty() && (out.back() == ' '  || out.back() == '.'))  out.pop_back();
    if (out.empty()) out = "unnamed";
    if (out.size() > 96) out.resize(96);
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
bool Package::load(const fs::path& file, std::string& err) {
    in_.open(file, std::ios::binary);
    if (!in_) { err = "cannot open " + file.string(); return false; }

    in_.seekg(0, std::ios::end);
    const auto end = static_cast<int64_t>(in_.tellg());
    if (end <= 0) { err = "file is empty"; return false; }
    size_ = static_cast<uint64_t>(end);
    in_.seekg(0, std::ios::beg);

    if (size_ < 0x100) { err = "file too small to hold a PKG header"; return false; }

    std::vector<uint8_t> hdr(0x100);
    if (!in_.read(reinterpret_cast<char*>(hdr.data()), 0x100)) { err = "cannot read header"; return false; }
    if (be32(hdr.data()) != kMagic) {
        err = "bad magic - this is not a PS4 PKG (expected 7F 43 4E 54)";
        return false;
    }

    return parse_header(err) && parse_entries(err);
}

bool Package::read_at(uint64_t off, void* buf, size_t n) const {
    if (off > size_ || n > size_ - off) return false;
    in_.clear();
    in_.seekg(static_cast<std::streamoff>(off), std::ios::beg);
    return static_cast<bool>(in_.read(static_cast<char*>(buf), static_cast<std::streamsize>(n)));
}

bool Package::parse_header(std::string& err) {
    std::vector<uint8_t> h(0x100);
    if (!read_at(0, h.data(), h.size())) { err = "cannot read header"; return false; }

    hdr_.type          = be32(h.data() + 0x04);
    hdr_.fileCount     = be32(h.data() + 0x0C);
    hdr_.entryCount    = be32(h.data() + 0x10);
    hdr_.scEntryCount  = be16(h.data() + 0x14);
    hdr_.entryCount2   = be16(h.data() + 0x16);
    hdr_.tableOffset   = be32(h.data() + 0x18);
    hdr_.entryDataSize = be32(h.data() + 0x1C);
    hdr_.bodyOffset    = be64(h.data() + 0x20);
    hdr_.bodySize      = be64(h.data() + 0x28);
    hdr_.contentOffset = be64(h.data() + 0x30);
    hdr_.contentSize   = be64(h.data() + 0x38);
    hdr_.drmType       = be32(h.data() + 0x70);
    hdr_.contentType   = be32(h.data() + 0x74);
    hdr_.contentFlags  = be32(h.data() + 0x78);
    hdr_.promoteSize   = be32(h.data() + 0x7C);
    hdr_.versionDate   = be32(h.data() + 0x80);
    hdr_.versionHash   = be32(h.data() + 0x84);

    const char* cid = reinterpret_cast<const char*>(h.data() + 0x40);
    size_t n = 0;
    while (n < 36 && cid[n] != '\0') ++n;
    hdr_.contentId.assign(cid, n);

    if (hdr_.entryCount == 0)      { err = "entry count is zero"; return false; }
    if (hdr_.entryCount > 100000)  { err = "implausible entry count"; return false; }

    const uint64_t table_end = static_cast<uint64_t>(hdr_.tableOffset) +
                               static_cast<uint64_t>(hdr_.entryCount) * kEntrySize;
    if (table_end > size_) { err = "entry table runs past end of file"; return false; }
    return true;
}

bool Package::parse_entries(std::string& err) {
    const size_t table_size = static_cast<size_t>(hdr_.entryCount) * kEntrySize;
    std::vector<uint8_t> table(table_size);
    if (!read_at(hdr_.tableOffset, table.data(), table.size())) {
        err = "cannot read entry table";
        return false;
    }

    // Names live right after the table; read a generous window of them once.
    const uint64_t name_base = static_cast<uint64_t>(hdr_.tableOffset) + table_size;
    size_t name_len = static_cast<size_t>(std::min<uint64_t>(std::max<uint32_t>(hdr_.entryDataSize, 4096),
                                                             64 * 1024));
    if (name_base >= size_) name_len = 0; else if (name_len > size_ - name_base) name_len = static_cast<size_t>(size_ - name_base);
    std::vector<uint8_t> names(name_len > 0 ? name_len : 0);
    if (name_len > 0) read_at(name_base, names.data(), names.size());

    ents_.clear();
    ents_.reserve(hdr_.entryCount);

    for (uint32_t i = 0; i < hdr_.entryCount; ++i) {
        const uint8_t* p = table.data() + static_cast<size_t>(i) * kEntrySize;

        Entry e;
        e.id     = be32(p + 0x00);
        const uint32_t name_off = be32(p + 0x04);
        e.flags1 = be32(p + 0x08);
        e.flags2 = be32(p + 0x0C);
        e.offset = be32(p + 0x10);
        e.size   = be32(p + 0x14);

        if (name_off != kNoName && name_off < names.size()) {
            size_t end = name_off;
            while (end < names.size() && names[end] != 0) ++end;
            std::string candidate(reinterpret_cast<const char*>(names.data()) + name_off, end - name_off);
            if (printable_text(candidate)) e.name = std::move(candidate);
        }

        // Clamp anything that points outside the file instead of trusting it.
        if (static_cast<uint64_t>(e.offset) + e.size > size_) {
            e.size = (e.offset < size_) ? static_cast<uint32_t>(size_ - e.offset) : 0;
        }
        ents_.push_back(std::move(e));
    }
    (void)err;
    return true;
}

// ---------------------------------------------------------------------------
std::string guess_ext(const Package& pkg, const Entry& e) {
    uint8_t p[8] = {0};
    const size_t n = std::min<size_t>(8, e.size);
    if (n < 4 || !pkg.read_at(e.offset, p, n)) return ".bin";

    if (p[0] == 0x89 && p[1] == 'P' && p[2] == 'N' && p[3] == 'G') return ".png";
    if (p[0] == 0xFF && p[1] == 0xD8 && p[2] == 0xFF)              return ".jpg";
    if (p[0] == 0x7F && p[1] == 'E' && p[2] == 'L' && p[3] == 'F') return ".elf";
    if (p[0] == 0x00 && p[1] == 'P' && p[2] == 'S' && p[3] == 'F') return ".sfo";
    if (p[0] == 'P' && p[1] == 'F' && p[2] == 'S' && p[3] == 0x00) return ".pfs";
    if (p[0] == 'p' && p[1] == 'l' && p[2] == 'g' && p[3] == 'o')  return ".playgo";
    if (std::memcmp(p, "<?xml", 5) == 0)                           return ".xml";
    if (p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF)              return ".xml";
    return ".bin";
}

void print_info(const Package& pkg, const fs::path& file) {
    const Header& h = pkg.header();

    std::cout << "\n=== PKG INFO ===\n";
    std::cout << "file            : " << file.filename().string() << "\n";
    std::cout << "size            : " << pkg.size() << " bytes (" << human_size(pkg.size()) << ")\n";
    std::cout << "content id      : " << (h.contentId.empty() ? "<none>" : h.contentId) << "\n";
    std::cout << "pkg type        : " << h.type << "\n";
    std::cout << "drm / ctype     : " << h.drmType << " / " << h.contentType << "\n";
    std::cout << "content flags   : 0x" << hex32(h.contentFlags) << "\n";
    std::cout << "entry count     : " << h.entryCount << "\n";
    std::cout << "table offset    : 0x" << hex32(h.tableOffset)
              << "  (entry data " << h.entryDataSize << " bytes)\n";
    std::cout << "body            : offset 0x" << std::hex << h.bodyOffset << std::dec
              << ", size " << h.bodySize << " (" << human_size(h.bodySize) << ")\n";

    uint64_t last_end = 0;
    for (const auto& e : pkg.entries())
        last_end = std::max<uint64_t>(last_end, static_cast<uint64_t>(e.offset) + e.size);

    std::cout << "last entry end  : " << last_end << " bytes\n";
    if (pkg.size() > last_end)
        std::cout << "trailing data   : " << (pkg.size() - last_end) << " bytes ("
                  << human_size(pkg.size() - last_end) << ")  <- not part of any entry\n";

    bool has_elf = false;
    for (const auto& e : pkg.entries()) {
        uint8_t p[4] = {0};
        if (e.size >= 4 && pkg.read_at(e.offset, p, 4) &&
            p[0] == 0x7F && p[1] == 'E' && p[2] == 'L' && p[3] == 'F') { has_elf = true; break; }
    }
    std::cout << "executable      : "
              << (has_elf ? "yes (ELF found)" : "NO - no eboot.bin / ELF inside")
              << "\n\n";
}

void print_list(const Package& pkg) {
    std::cout << "=== ENTRIES (" << pkg.entries().size() << ") ===\n";
    std::cout << std::left << std::setw(10) << "ID" << std::setw(12) << "OFFSET"
              << std::setw(11) << "SIZE" << "TYPE / NAME\n";
    std::cout << std::string(78, '-') << "\n";

    for (const auto& e : pkg.entries()) {
        const std::string ext  = guess_ext(pkg, e);
        const std::string name = e.name.empty() ? "<no-name>" : e.name;
        std::cout << std::left << std::setw(10) << hex32(e.id)
                  << std::setw(12) << ("0x" + hex32(e.offset))
                  << std::setw(11) << e.size
                  << ext << "  " << name << "\n";
    }
    std::cout << "\n";
}

bool extract_all(const Package& pkg, const fs::path& out_dir, std::string& err) {
    std::error_code ec;
    fs::create_directories(out_dir, ec);
    if (ec) { err = "cannot create output directory: " + ec.message(); return false; }

    std::vector<char> buf(1024 * 1024);
    size_t written = 0;

    for (const auto& e : pkg.entries()) {
        std::string base = e.name.empty() ? ("entry_" + hex32(e.id)) : sanitize(e.name);
        if (fs::path(base).extension().empty()) base += guess_ext(pkg, e);

        const fs::path out = out_dir / base;
        std::ofstream of(out, std::ios::binary);
        if (!of) { std::cerr << "  ! skip (cannot write): " << out.string() << "\n"; continue; }

        uint64_t left = e.size;
        uint64_t pos  = e.offset;
        bool ok = true;
        while (left > 0) {
            const auto take = static_cast<size_t>(std::min<uint64_t>(left, buf.size()));
            if (!pkg.read_at(pos, buf.data(), take) ||
                !of.write(buf.data(), static_cast<std::streamsize>(take))) { ok = false; break; }
            pos  += take;
            left -= take;
        }
        of.close();
        if (!ok) { std::cerr << "  ! partial: " << out.string() << "\n"; continue; }

        std::cout << "  + " << out.string() << "  (" << e.size << " bytes)\n";
        ++written;
    }

    std::cout << "\nExtracted " << written << "/" << pkg.entries().size()
              << " entries to: " << out_dir.string() << "\n";
    return written > 0;
}

}  // namespace pkg
}  // namespace ps4dl

// ===================== ui.hpp ======================================================
// ============================================================================
//  ui.hpp  -  the download screen
// ----------------------------------------------------------------------------
//  Pure ANSI drawing: the whole screen is rebuilt from a ViewState and written
//  in one go with the cursor parked at home position, which is what keeps it
//  flicker-free at ~10 fps.
// ============================================================================



namespace ps4dl {

struct ViewState {
    std::string fileName = "download.bin";
    std::string source   = "-";
    std::string target   = "-";
    std::string status   = "queued";   // queued | downloading | done | failed | cancelled
    std::string note;                  // error text / extra hint (optional)

    uint64_t done    = 0;
    uint64_t total   = 0;
    double   speed   = 0.0;
    double   elapsed = 0.0;
    bool     resumed = false;
};

class Screen {
public:
    explicit Screen(Theme theme) : theme_(std::move(theme)) {}

    // Clears, draws the full screen, leaves the cursor hidden at the top-left
    // of the next line. Safe to call repeatedly.
    void draw(const ViewState& v);

    // Restores the cursor/scroll state; call once before exiting.
    static void finish();

private:
    Theme theme_;
};

}  // namespace ps4dl

// ============================================================================
//  qr.inc  -  self-contained QR code encoder (byte mode, ECC level L)
// ----------------------------------------------------------------------------
//  Used by the download screen: the link being fetched is rendered as a real,
//  scannable QR code so the same file can be grabbed from a phone.
//
//  Scope: versions 1..10 (up to 271 bytes), error correction level L.
//  Everything is plain C++17, no libraries. The output matrix matches what a
//  standard encoder produces (same mask selection rules from ISO/IEC 18004).
// ============================================================================
namespace ps4dl {
namespace qr {

struct Matrix {
    int size = 0;
    std::vector<unsigned char> cell;   // 1 = dark

    bool at(int x, int y) const {
        return cell[static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x)] != 0;
    }
    void set(int x, int y, bool dark) {
        cell[static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x)] =
            dark ? 1 : 0;
    }
};

namespace impl {

// --- GF(256) arithmetic, primitive polynomial 0x11D -------------------------
inline unsigned char gf_mul(unsigned char a, unsigned char b) {
    int r = 0, x = a, y = b;
    while (y) {
        if (y & 1) r ^= x;
        x <<= 1;
        if (x & 0x100) x ^= 0x11D;
        y >>= 1;
    }
    return static_cast<unsigned char>(r);
}

inline unsigned char gf_pow2(int e) {
    int v = 1;
    for (int i = 0; i < e % 255; ++i) {
        v <<= 1;
        if (v & 0x100) v ^= 0x11D;
    }
    return static_cast<unsigned char>(v);
}

// Generator polynomial for `n` error correction codewords (coefficient index =
// power of x, leading coefficient is last and equals 1).
inline std::vector<unsigned char> rs_generator(int n) {
    std::vector<unsigned char> p(1, 1);
    for (int i = 0; i < n; ++i) {
        const unsigned char a = gf_pow2(i);
        std::vector<unsigned char> q(p.size() + 1, 0);
        for (size_t j = 0; j < p.size(); ++j) {
            q[j + 1] ^= p[j];
            q[j] ^= gf_mul(p[j], a);
        }
        p.swap(q);
    }
    return p;
}

inline std::vector<unsigned char> rs_ecc(const std::vector<unsigned char>& data, int n) {
    const std::vector<unsigned char> g = rs_generator(n);
    std::vector<unsigned char> rem(static_cast<size_t>(n), 0);
    for (unsigned char d : data) {
        const unsigned char factor = static_cast<unsigned char>(d ^ rem[0]);
        for (int i = 0; i + 1 < n; ++i) rem[static_cast<size_t>(i)] = rem[static_cast<size_t>(i + 1)];
        rem[static_cast<size_t>(n - 1)] = 0;
        for (int i = 0; i < n; ++i)
            rem[static_cast<size_t>(i)] ^=
                gf_mul(g[static_cast<size_t>(n - 1 - i)], factor);
    }
    return rem;
}

// --- per-version tables (ECC level L) ---------------------------------------
struct Block {
    int count;      // number of blocks in this group
    int data;       // data codewords per block
    int ecc;        // error correction codewords per block
};

inline std::vector<Block> blocks_for(int version) {
    switch (version) {
        case 1:  return {{1, 19, 7}};
        case 2:  return {{1, 34, 10}};
        case 3:  return {{1, 55, 15}};
        case 4:  return {{1, 80, 20}};
        case 5:  return {{1, 108, 26}};
        case 6:  return {{2, 68, 18}};
        case 7:  return {{2, 78, 20}};
        case 8:  return {{2, 97, 24}};
        case 9:  return {{2, 116, 30}};
        case 10: return {{2, 68, 18}, {2, 69, 18}};
        default: return {};
    }
}

inline std::vector<int> align_centers(int version) {
    switch (version) {
        case 1:  return {};
        case 2:  return {6, 18};
        case 3:  return {6, 22};
        case 4:  return {6, 26};
        case 5:  return {6, 30};
        case 6:  return {6, 34};
        case 7:  return {6, 22, 38};
        case 8:  return {6, 24, 42};
        case 9:  return {6, 26, 46};
        case 10: return {6, 28, 50};
        default: return {};
    }
}

// --- bit buffer -------------------------------------------------------------
struct Bits {
    std::vector<unsigned char> bytes;
    int len = 0;

    void push(unsigned value, int n) {
        for (int i = n - 1; i >= 0; --i) {
            if (len % 8 == 0) bytes.push_back(0);
            if ((value >> i) & 1u)
                bytes[bytes.size() - 1] |= static_cast<unsigned char>(0x80 >> (len % 8));
            ++len;
        }
    }
};

// --- module placement -------------------------------------------------------
struct Canvas {
    int size = 0;
    std::vector<unsigned char> dark;
    std::vector<unsigned char> fixed;   // 1 = function pattern / reserved

    explicit Canvas(int s) : size(s), dark(static_cast<size_t>(s * s), 0),
                             fixed(static_cast<size_t>(s * s), 0) {}

    void put(int x, int y, bool d) {
        dark[static_cast<size_t>(y * size + x)] = d ? 1 : 0;
        fixed[static_cast<size_t>(y * size + x)] = 1;
    }
    bool is_fixed(int x, int y) const { return fixed[static_cast<size_t>(y * size + x)] != 0; }
    bool is_dark(int x, int y) const { return dark[static_cast<size_t>(y * size + x)] != 0; }
};

inline void place_finder(Canvas& c, int cx, int cy) {
    for (int dy = -1; dy <= 7; ++dy) {
        for (int dx = -1; dx <= 7; ++dx) {
            const int x = cx + dx, y = cy + dy;
            if (x < 0 || y < 0 || x >= c.size || y >= c.size) continue;
            const bool in = dx >= 0 && dx <= 6 && dy >= 0 && dy <= 6;
            const bool ring = (dx == 0 || dx == 6 || dy == 0 || dy == 6) && in;
            const bool core = dx >= 2 && dx <= 4 && dy >= 2 && dy <= 4;
            c.put(x, y, in && (ring || core));
        }
    }
}

inline void place_alignment(Canvas& c, int cx, int cy) {
    for (int dy = -2; dy <= 2; ++dy)
        for (int dx = -2; dx <= 2; ++dx) {
            const int ax = std::abs(dx), ay = std::abs(dy);
            const bool d = (ax == 2 || ay == 2 || (ax == 0 && ay == 0));
            c.put(cx + dx, cy + dy, d);
        }
}

inline void place_function_patterns(Canvas& c, int version) {
    const int n = c.size;
    place_finder(c, 0, 0);
    place_finder(c, n - 7, 0);
    place_finder(c, 0, n - 7);

    // timing patterns
    for (int i = 8; i < n - 8; ++i) {
        c.put(i, 6, i % 2 == 0);
        c.put(6, i, i % 2 == 0);
    }

    // alignment patterns
    const std::vector<int> centers = align_centers(version);
    for (int cy : centers)
        for (int cx : centers) {
            if ((cx == 6 && cy == 6) || (cx == 6 && cy == n - 7) || (cx == n - 7 && cy == 6))
                continue;
            place_alignment(c, cx, cy);
        }

    // reserve the format information areas (dark module included)
    for (int i = 0; i <= 8; ++i) {
        if (i == 6) continue;   // (6,8) and (8,6) belong to the timing patterns
        c.put(i, 8, false);
        c.put(8, i, false);
    }
    for (int i = 0; i < 8; ++i) {
        c.put(n - 1 - i, 8, false);
        c.put(8, n - 1 - i, false);
    }
    c.put(8, n - 8, true);   // the always-dark module

    // reserve the version information areas (version >= 7)
    if (version >= 7) {
        for (int i = 0; i < 6; ++i)
            for (int j = 0; j < 3; ++j) {
                c.put(n - 11 + j, i, false);
                c.put(i, n - 11 + j, false);
            }
    }
}

inline void place_data(Canvas& c, const std::vector<unsigned char>& codewords) {
    const int n = c.size;
    size_t bit = 0;
    const size_t total = codewords.size() * 8;
    int x = n - 1;
    bool upward = true;
    while (x > 0) {
        if (x == 6) --x;                 // skip the vertical timing column
        for (int k = 0; k < n; ++k) {
            const int y = upward ? (n - 1 - k) : k;
            for (int dx = 0; dx < 2; ++dx) {
                const int cx = x - dx;
                if (c.is_fixed(cx, y)) continue;
                bool d = false;
                if (bit < total) {
                    d = ((codewords[bit / 8] >> (7 - (bit % 8))) & 1) != 0;
                    ++bit;
                }
                c.dark[static_cast<size_t>(y * n + cx)] = d ? 1 : 0;
            }
        }
        upward = !upward;
        x -= 2;
    }
}

inline bool mask_bit(int mask, int x, int y) {
    switch (mask) {
        case 0: return (x + y) % 2 == 0;
        case 1: return y % 2 == 0;
        case 2: return x % 3 == 0;
        case 3: return (x + y) % 3 == 0;
        case 4: return (y / 2 + x / 3) % 2 == 0;
        case 5: return (x * y) % 2 + (x * y) % 3 == 0;
        case 6: return ((x * y) % 2 + (x * y) % 3) % 2 == 0;
        case 7: return ((x + y) % 2 + (x * y) % 3) % 2 == 0;
        default: return false;
    }
}

inline unsigned version_bits(int version) {
    unsigned v = static_cast<unsigned>(version);
    unsigned rem = v;
    for (int i = 0; i < 12; ++i) rem = (rem << 1) ^ ((rem >> 11) & 1 ? 0x1F25 : 0);
    return ((v << 12) | rem) & 0x3FFFF;
}

inline void write_format(Canvas& c, int mask) {
    const int n = c.size;
    // ECC level L is 0b01 -> data = (01 << 3) | mask
    unsigned data = (0b01u << 3) | static_cast<unsigned>(mask);
    unsigned v = data;
    for (int i = 0; i < 10; ++i) v = (v << 1) ^ ((v >> 9) & 1 ? 0x537 : 0);
    const unsigned bits = ((data << 10) | v) ^ 0x5412;

    auto bit = [&](int i) { return ((bits >> i) & 1u) != 0; };

    for (int i = 0; i <= 5; ++i) c.put(8, i, bit(i));
    c.put(8, 7, bit(6));
    c.put(8, 8, bit(7));
    c.put(7, 8, bit(8));
    for (int i = 9; i <= 14; ++i) c.put(14 - i, 8, bit(i));

    for (int i = 0; i <= 7; ++i) c.put(n - 1 - i, 8, bit(i));
    for (int i = 8; i <= 14; ++i) c.put(8, n - 15 + i, bit(i));
    c.put(8, n - 8, true);
}

inline void write_version(Canvas& c, int version) {
    if (version < 7) return;
    const int n = c.size;
    const unsigned bits = version_bits(version);
    for (int i = 0; i < 18; ++i) {
        const bool b = ((bits >> i) & 1u) != 0;
        const int a = i / 3, bq = i % 3;
        c.put(n - 11 + bq, a, b);
        c.put(a, n - 11 + bq, b);
    }
}

inline int penalty(const Canvas& c) {
    const int n = c.size;
    int score = 0;

    // rule 1: runs of five or more
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < n; ++i) {
            int run = 1;
            for (int j = 1; j < n; ++j) {
                const bool a = pass == 0 ? c.is_dark(j, i) : c.is_dark(i, j);
                const bool b = pass == 0 ? c.is_dark(j - 1, i) : c.is_dark(i, j - 1);
                if (a == b) {
                    ++run;
                } else {
                    if (run >= 5) score += 3 + (run - 5);
                    run = 1;
                }
            }
            if (run >= 5) score += 3 + (run - 5);
        }
    }

    // rule 2: 2x2 blocks of one colour
    for (int y = 0; y + 1 < n; ++y)
        for (int x = 0; x + 1 < n; ++x) {
            const bool d = c.is_dark(x, y);
            if (d == c.is_dark(x + 1, y) && d == c.is_dark(x, y + 1) &&
                d == c.is_dark(x + 1, y + 1))
                score += 3;
        }

    // rule 3: 1011101 0000 / 0000 1011101 patterns
    for (int pass = 0; pass < 2; ++pass) {
        for (int i = 0; i < n; ++i) {
            for (int j = 0; j + 10 < n; ++j) {
                bool a = true, b = true;
                static const int p1[11] = {1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0};
                static const int p2[11] = {0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1};
                for (int k = 0; k < 11; ++k) {
                    const bool d = pass == 0 ? c.is_dark(j + k, i) : c.is_dark(i, j + k);
                    if (d != (p1[k] != 0)) a = false;
                    if (d != (p2[k] != 0)) b = false;
                }
                if (a) score += 40;
                if (b) score += 40;
            }
        }
    }

    // rule 4: deviation from a 50 % dark ratio
    int dark = 0;
    for (int i = 0; i < n * n; ++i) dark += c.dark[static_cast<size_t>(i)] ? 1 : 0;
    const double ratio = 100.0 * static_cast<double>(dark) / static_cast<double>(n * n);
    const int k = static_cast<int>((ratio > 50.0 ? ratio - 50.0 : 50.0 - ratio) / 5.0);
    score += 10 * k;

    return score;
}

}  // namespace impl

// Encode `text` (byte mode, ECC L). Returns an empty matrix when the text does
// not fit in version 10.
inline Matrix encode(const std::string& text) {
    using namespace impl;

    int version = 0;
    std::vector<Block> blocks;
    int data_total = 0;
    for (int v = 1; v <= 10; ++v) {
        const std::vector<Block> b = blocks_for(v);
        int cap = 0;
        for (const Block& g : b) cap += g.count * g.data;
        const int overhead = (v <= 9 ? 12 : 20) / 8 * 8;   // mode + length, in bits
        (void)overhead;
        const int len_bits = (v <= 9) ? 8 : 16;
        const int need_bits = 4 + len_bits + static_cast<int>(text.size()) * 8;
        if (need_bits <= cap * 8) {
            version = v;
            blocks = b;
            data_total = cap;
            break;
        }
    }
    if (version == 0) return Matrix{};

    // --- bit stream ---------------------------------------------------------
    Bits bits;
    bits.push(0b0100, 4);                                    // byte mode
    bits.push(static_cast<unsigned>(text.size()), version <= 9 ? 8 : 16);
    for (unsigned char ch : text) bits.push(ch, 8);

    const size_t capacity_bits = static_cast<size_t>(data_total) * 8;
    const int term = static_cast<int>(std::min<size_t>(4, capacity_bits - static_cast<size_t>(bits.len)));
    bits.push(0, term);
    while (bits.len % 8 != 0) bits.push(0, 1);

    std::vector<unsigned char> data = bits.bytes;
    for (unsigned char pad = 0xEC; data.size() < static_cast<size_t>(data_total); pad ^= 0xEC ^ 0x11)
        data.push_back(pad);

    // --- blocks, ECC, interleave -------------------------------------------
    std::vector<std::vector<unsigned char>> dblocks, eblocks;
    size_t pos = 0;
    int max_data = 0, ecc_len = 0;
    for (const Block& g : blocks) {
        for (int i = 0; i < g.count; ++i) {
            std::vector<unsigned char> d(data.begin() + static_cast<long>(pos),
                                         data.begin() + static_cast<long>(pos) + g.data);
            pos += static_cast<size_t>(g.data);
            dblocks.push_back(d);
            eblocks.push_back(rs_ecc(d, g.ecc));
            if (g.data > max_data) max_data = g.data;
            ecc_len = g.ecc;
        }
    }

    std::vector<unsigned char> stream;
    for (int i = 0; i < max_data; ++i)
        for (const auto& b : dblocks)
            if (i < static_cast<int>(b.size())) stream.push_back(b[static_cast<size_t>(i)]);
    for (int i = 0; i < ecc_len; ++i)
        for (const auto& b : eblocks) stream.push_back(b[static_cast<size_t>(i)]);

    // --- matrix -------------------------------------------------------------
    const int size = 17 + 4 * version;
    Canvas base(size);
    place_function_patterns(base, version);
    place_data(base, stream);

    Canvas best(size);
    int best_score = -1;
    for (int mask = 0; mask < 8; ++mask) {
        Canvas c = base;
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x) {
                if (c.is_fixed(x, y)) continue;
                if (mask_bit(mask, x, y))
                    c.dark[static_cast<size_t>(y * size + x)] ^= 1;
            }
        write_format(c, mask);
        write_version(c, version);
        const int s = penalty(c);
        if (best_score < 0 || s < best_score) {
            best_score = s;
            best = c;
        }
    }

    Matrix out;
    out.size = size;
    out.cell = best.dark;
    return out;
}

}  // namespace qr
}  // namespace ps4dl


// ============================================================================
//  ui.cpp  -  the download screen (neon / console edition)
// ----------------------------------------------------------------------------
//  The layout follows the artwork that ships with the project:
//
//      [ SETTINGS ] [ HOME ]            <- top-right controls
//         ██   ██  ██   big title
//     ╭─────────╮  ╭─────────────────────────────╮
//     │  QR     │  │ ▼ DOWNLOADING...       72%  │
//     │ (link)  │  │ ████████████░░░░░░░░░       │
//     ╰─────────╯  │ 13.7 MB / 18.8 MB  0 B/S    │
//                  ╰─────────────────────────────╯
//        ▬▬▬▬  ➤ @PlayStationps4as  ▬▬▬▬
//
//  Everything is redrawn each frame (clear-line + write) so no terminal specific
//  clear tricks are needed. Colours degrade gracefully when NO_COLOR is set and
//  the whole thing collapses to a single-column card on narrow terminals.
// ============================================================================
namespace ps4dl {
namespace {

// --- string helpers (UTF-8: we only use single width glyphs) ----------------
int u_width(const std::string& s) {
    int w = 0;
    for (unsigned char c : s)
        if ((c & 0xC0) != 0x80) ++w;
    return w;
}

std::string u_cut(const std::string& s, int maxw) {
    if (maxw <= 0) return "";
    if (u_width(s) <= maxw) return s;
    std::string out;
    int w = 0;
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len = 1;
        if      ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (i + len > s.size()) break;
        if (w + 1 >= maxw) break;
        out.append(s, i, len);
        ++w;
        i += len;
    }
    out += "…";
    return out;
}

std::string u_rep(const std::string& g, int n) {
    std::string out;
    if (n <= 0) return out;
    out.reserve(g.size() * static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) out += g;
    return out;
}

// --- one screen line, built from styled segments ---------------------------
struct Row {
    std::string bgc;
    std::vector<std::string> parts;
    int w = 0;

    explicit Row(std::string background = "") : bgc(std::move(background)) {}

    void add(const std::string& text, const std::string& color = "", bool boldtext = false) {
        if (text.empty()) return;
        std::string s = bgc;
        if (boldtext) s += term::bold();
        s += color;
        s += text;
        if (!color.empty() || boldtext || !bgc.empty()) s += term::reset();
        parts.push_back(std::move(s));
        w += u_width(text);
    }

    void pad(int n) {
        if (n <= 0) return;
        parts.push_back(bgc + std::string(static_cast<size_t>(n), ' '));
        w += n;
    }

    void join(const Row& other) {
        w += other.w;
        for (const auto& p : other.parts) parts.push_back(p);
    }

    std::string str() const {
        std::string s = bgc;
        for (const auto& p : parts) s += p;
        return s;
    }
};

// --- QR with half blocks ----------------------------------------------------
struct QrBlock {
    std::vector<std::string> lines;   // ready to print, one per text row
    int width = 0;
    int height = 0;
    std::string border_bg;
    bool empty = true;
};

QrBlock render_qr(const std::string& payload, const Theme& theme, int quiet) {
    QrBlock out;
    static std::string cached_key;
    static qr::Matrix cached;
    if (cached_key != payload) {
        cached = qr::encode(payload);
        cached_key = payload;
    }
    if (cached.size == 0) return out;

    const int n = cached.size;
    const int m = n + quiet * 2;
    const std::string light = term::bg(theme.text);
    const std::string dark  = term::fg(theme.bg);

    auto at = [&](int x, int y) {
        if (x < quiet || y < quiet || x >= quiet + n || y >= quiet + n) return false;
        return cached.at(x - quiet, y - quiet);
    };

    for (int y = 0; y < m; y += 2) {
        std::string line;
        for (int x = 0; x < m; ++x) {
            const bool top = at(x, y);
            const bool bottom = (y + 1 < m) ? at(x, y + 1) : false;
            const char* gl = (top && bottom) ? "█" : top ? "▀" : bottom ? "▄" : " ";
            line += light + dark + gl + term::reset();
        }
        out.lines.push_back(std::move(line));
    }
    out.width = m;
    out.height = static_cast<int>(out.lines.size());
    out.empty = false;
    return out;
}

}  // namespace

void Screen::draw(const ViewState& v) {
    const int termw = term::width();
    const int termh = term::height();

    const std::string c_border = term::fg(theme_.border);
    const std::string c_dim    = term::fg(theme_.dim);
    const std::string c_text   = term::fg(theme_.text);
    const std::string c_acc    = term::fg(theme_.accent);
    const std::string c_acc2   = term::fg(theme_.accent2);
    const std::string bg_panel = term::bg(theme_.panel);

    const double pct = (v.total > 0)
                           ? std::min(1.0, static_cast<double>(v.done) / static_cast<double>(v.total))
                           : 0.0;

    const std::string st = v.status;
    const std::string st_color = st == "done"      ? term::fg(theme_.ok)
                               : st == "failed"    ? term::fg(theme_.err)
                               : st == "cancelled" ? term::fg(theme_.warn)
                                                   : c_acc2;

    const std::string title = st == "done"      ? "COMPLETE"
                            : st == "failed"    ? "FAILED"
                            : st == "cancelled" ? "CANCELLED"
                            : st == "queued"    ? "QUEUED"
                                                : "DOWNLOADING";

    const int W = std::min(std::max(termw - 4, 40), 96);
    const int margin = std::max(0, (termw - W) / 2);
    const bool compact = (W < 78) || (termh > 0 && termh < 26);

    std::vector<Row> out;
    out.reserve(32);

    // ---------------------------------------------------------------- controls
    {
        Row r;
        const std::string buttons = "[ SETTINGS ] [ HOME ]";
        r.pad(std::max(0, W - u_width(buttons)));
        r.add("[ ", c_dim);
        r.add("SETTINGS", c_text, true);
        r.add(" ] ", c_dim);
        r.add("[ ", c_dim);
        r.add("HOME", c_text, true);
        r.add(" ]", c_dim);
        out.push_back(std::move(r));
    }
    {
        Row r;
        r.pad(std::max(0, W - 18));
        r.add("ps4dl console", c_dim);
        r.pad(std::max(0, W - r.w));
        out.push_back(std::move(r));
    }

    // ------------------------------------------------------------------ banner
    if (!compact) {
        const auto art = font5x7::render("PS4DL", /*wide=*/true);
        const int artw = art.empty() ? 0 : u_width(art.front());
        const int pad = std::max(0, (W - artw) / 2);
        for (const std::string& line : art) {
            Row r;
            r.pad(pad);
            size_t i = 0;
            while (i < line.size()) {
                const bool on = line[i] == '#';
                size_t j = i;
                while (j < line.size() && (line[j] == '#') == on) ++j;
                const double t = line.empty() ? 0.0 : static_cast<double>(i) / static_cast<double>(line.size());
                if (on) r.add(u_rep("█", static_cast<int>(j - i)), term::fg(term::mix(theme_.accent, theme_.accent2, t)));
                else    r.pad(static_cast<int>(j - i));
                i = j;
            }
            r.pad(std::max(0, W - r.w));
            out.push_back(std::move(r));
        }
        {
            Row r;
            r.pad(std::max(0, (W - 34) / 2));
            r.add("PS4 PACKAGE DOWNLOAD MANAGER", c_dim);
            out.push_back(std::move(r));
            Row blank;
            out.push_back(std::move(blank));
        }
    }

    // ----------------------------------------------------------- download card
    const std::string payload = (v.source.rfind("http", 0) == 0) ? v.source : v.fileName;
    QrBlock qr;
    if (!compact) qr = render_qr(payload, theme_, 2);

    const int gap = 2;
    int leftw = qr.empty ? 0 : qr.width + 2;
    int cardw = W - (leftw > 0 ? leftw + gap : 0);
    if (leftw > 0 && cardw < 46) { leftw = 0; cardw = W; }   // not enough room: drop the QR

    // --- big percentage on the right of the card -----------------------------
    std::string pct_text = "?";
    if (v.total > 0) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "%d", static_cast<int>(pct * 100.0 + 0.5));
        pct_text = buf;
    }
    auto big = font5x7::render(pct_text, /*wide=*/true);
    const int bigw = big.empty() ? 0 : u_width(big.front());
    const int interior  = cardw - 2;                       // cells between the borders
    const int digit_need = bigw + 3;                       // big digits + right gutter
    const bool use_big = (v.total > 0) && (interior - 4 - digit_need >= 18);

    // text column: everything the digits do not use
    const std::string pct_txt = v.total > 0 ? pct_text + "%" : "?";
    const int pct_need = use_big ? 0 : u_width(pct_txt) + 2;
    const int left_text_w = interior - 4 - (use_big ? digit_need : pct_need);

    std::vector<Row> card;   // inner rows, bg panel, width = inner
    auto push_left = [&](const Row& r) {
        Row line(bg_panel);
        line.pad(2);
        line.join(r);
        line.pad(std::max(0, left_text_w - r.w));
        line.pad(2);
        card.push_back(std::move(line));
    };

    struct Piece { std::string text; std::string color; bool bold; };

    auto body_row = [&](std::initializer_list<Piece> pieces, int maxw) {
        Row r(bg_panel);
        int left = maxw;
        for (const Piece& p : pieces) {
            if (left <= 0) break;
            const std::string t = u_cut(p.text, left);
            r.add(t, p.color, p.bold);
            left -= u_width(t);
        }
        return r;
    };

    // row 0: status
    {
        const std::string tail = v.resumed ? "  ·  RESUMED" : "";
        push_left(body_row({{"\u25bc ", st_color, true}, {title, st_color, true}, {tail, c_dim, false}},
                           std::max(6, left_text_w)));
    }

    // rows: bar, sizes, speed, name, source
    {
        Row bar(bg_panel);
        const int barw = std::max(10, std::min(left_text_w, 60));
        const int filled = static_cast<int>(pct * barw + 0.5);
        const int groups = 6;
        for (int g = 0; g < groups; ++g) {
            const int from = filled * g / groups;
            const int to   = filled * (g + 1) / groups;
            const term::Rgb c = term::mix(theme_.bar_fill, theme_.accent2,
                                          static_cast<double>(g) / groups);
            bar.add(u_rep("\u2588", to - from), term::fg(c));
        }
        bar.add(u_rep("\u2591", barw - filled), term::fg(theme_.bar_empty));
        push_left(bar);

        push_left(Row(bg_panel));   // breathing room under the bar

        push_left(body_row({{"\u25cf ", pct >= 1.0 ? term::fg(theme_.ok) : c_acc2, false},
                            {human_size(v.done), c_text, true},
                            {" / ", c_dim, false},
                            {v.total > 0 ? human_size(v.total) : std::string("?"), c_dim, false}},
                           left_text_w));

        {
            std::string eta;
            if (v.total > v.done && v.speed > 1.0)
                eta = "   ETA " + clock_str(static_cast<double>(v.total - v.done) / v.speed);
            else
                eta = "   ELAPSED " + clock_str(v.elapsed);
            // drop the timing when the card is too narrow instead of overflowing
            if (u_width(std::string("SPEED ") + human_speed(v.speed) + eta) > left_text_w) eta.clear();
            push_left(body_row({{"SPEED ", c_dim, false}, {human_speed(v.speed), c_acc2, true},
                                {eta, c_text, false}}, left_text_w));
        }

        push_left(body_row({{v.fileName, c_text, false}}, left_text_w));
        push_left(body_row({{v.note.empty() ? v.source : v.note,
                            v.note.empty() ? c_dim : term::fg(theme_.err), false}}, left_text_w));
    }
    while (static_cast<int>(card.size()) < 7) {
        push_left(Row(bg_panel));
    }

    // compose the card box
    std::vector<Row> cardbox;
    {
        Row top(bg_panel);
        top.add("╭", c_border);
        top.add(u_rep("─", cardw - 2), c_border);
        top.add("╮", c_border);
        cardbox.push_back(std::move(top));
    }
    for (size_t i = 0; i < card.size(); ++i) {
        Row line(bg_panel);
        line.join(card[i]);
        if (use_big && i < big.size()) {
            const std::string& art = big[i];
            // big digit slice, right aligned inside the card
            Row num(bg_panel);
            const int free_cells = interior - line.w;
            num.pad(std::max(0, free_cells - bigw - 3));
            for (char ch : art)
                if (ch == '#') num.add("█", term::fg(term::mix(theme_.accent2, theme_.text, 0.35)));
                else           num.pad(1);
            num.pad(3);
            line.join(num);
        } else if (i == 0 && !use_big) {
            Row num(bg_panel);
            const std::string txt = pct_txt;
            const int free_cells = interior - line.w;
            num.pad(std::max(0, free_cells - u_width(txt) - 1));
            num.add(txt, pct >= 1.0 ? term::fg(theme_.ok) : c_text, true);
            num.pad(1);
            line.join(num);
        }
        line.pad(std::max(0, cardw - 2 - line.w));
        Row wrapped(bg_panel);
        wrapped.add("│", c_border);
        wrapped.join(line);
        wrapped.add("│", c_border);
        cardbox.push_back(std::move(wrapped));
    }
    {
        Row bottom(bg_panel);
        bottom.add("╰", c_border);
        bottom.add(u_rep("─", cardw - 2), c_border);
        bottom.add("╯", c_border);
        cardbox.push_back(std::move(bottom));
    }

    // -------------------------------------------------------------- QR card
    std::vector<Row> qrbox;
    if (leftw > 0 && !qr.empty) {
        {
            Row top;
            top.add("╭", c_border);
            top.add(u_rep("─", qr.width), c_border);
            top.add("╮", c_border);
            qrbox.push_back(std::move(top));
        }
        for (const std::string& line : qr.lines) {
            Row r;
            r.add("│", c_border);
            r.parts.push_back(line);
            r.w += qr.width;
            r.add("│", c_border);
            qrbox.push_back(std::move(r));
        }
        {
            Row bottom;
            bottom.add("│", c_border);
            const std::string caption = "SCAN ON PHONE";
            const int cap_pad = std::max(0, (qr.width - u_width(caption)) / 2);
            bottom.parts.push_back(term::bg(theme_.text) +
                                   std::string(static_cast<size_t>(cap_pad), ' ') + caption +
                                   std::string(static_cast<size_t>(std::max(0, qr.width - cap_pad - u_width(caption))), ' ') +
                                   term::reset());
            bottom.w += qr.width;
            bottom.add("│", c_border);
            qrbox.push_back(std::move(bottom));
        }
        {
            Row bottom;
            bottom.add("╰", c_border);
            bottom.add(u_rep("─", qr.width), c_border);
            bottom.add("╯", c_border);
            qrbox.push_back(std::move(bottom));
        }
    }

    // ------------------------------------------------------------- merge block
    const size_t blockh = std::max(cardbox.size(), qrbox.size());
    for (size_t i = 0; i < blockh; ++i) {
        Row r;
        if (!qrbox.empty()) {
            if (i < qrbox.size()) r.join(qrbox[i]);
            else                  r.pad(leftw + 2);
            r.pad(gap);
        }
        if (i < cardbox.size()) r.join(cardbox[i]);
        out.push_back(std::move(r));
    }

    // -------------------------------------------------------------------- notes
    {
        Row r;
        const std::string target = v.target;
        r.pad(2);
        r.add("SAVED TO  ", c_dim);
        r.add(u_cut(target, std::max(10, W - 13)), c_dim);
        out.push_back(std::move(r));
    }

    // -------------------------------------------------------------- bottom bar
    {
        Row r;
        const std::string handle = " ➤  @PlayStationps4as ";
        const int left = std::max(0, (W - u_width(handle)) / 2);
        const int right = std::max(0, W - left - u_width(handle));
        r.add(u_rep("▬", left), c_acc);
        r.add(handle, c_text, true);
        r.add(u_rep("▬", right), c_acc);
        out.push_back(std::move(r));
    }
    {
        Row r;
        const std::string hint = "ctrl-c cancel  ·  resume automatic";
        r.pad(std::max(0, (W - u_width(hint)) / 2));
        r.add("ctrl-c cancel", c_dim);
        r.add("  ·  ", c_dim);
        r.add("resume automatic", c_dim);
        out.push_back(std::move(r));
    }
    {
        Row r;
        r.pad(std::max(0, (W - u_width(theme_.name)) / 2));
        r.add(theme_.name, c_dim);
        out.push_back(std::move(r));
    }

    // ------------------------------------------------------------------ output
    std::string frame = term::home();
    const std::string indent(static_cast<size_t>(margin), ' ');
    for (const Row& r : out) {
        frame += term::clear_line();
        frame += indent;
        frame += r.str();
        frame += "\n";
    }
    frame += term::clear_line();
    std::cout << frame << std::flush;
}

void Screen::finish() {
    std::cout << term::show_cursor() << term::reset() << "\n" << std::flush;
}

}  // namespace ps4dl


// ============================================================================
//  main.cpp  -  ps4dl: download manager with a live download screen + PKG tools
// ----------------------------------------------------------------------------
//  Commands
//      ps4dl get <url|file> [target]     download (resumable) with live screen
//      ps4dl demo                        animated download screen, no network
//      ps4dl pkg info    <file.pkg>      package header
//      ps4dl pkg list    <file.pkg>      entry table
//      ps4dl pkg extract <file.pkg> <dir>
//      ps4dl art [dir]                   export ICON0.PNG / PIC1.PNG from assets
//      ps4dl theme                       show the active colour palette
//      ps4dl banner <text>               render text with the built-in font
//
//  Exit codes: 0 ok, 1 usage, 2 failure/cancelled
// ============================================================================


namespace {

using namespace ps4dl;

constexpr const char* kVersion = "1.0.0";

std::atomic<bool> g_cancel{false};

fs::path g_assets;   // resolved once in main()

void on_signal(int) { g_cancel.store(true); }

// ---------------------------------------------------------------------------
//  asset discovery: env var -> next to the binary -> current directory
// ---------------------------------------------------------------------------
fs::path find_assets(const char* argv0) {
    std::error_code ec;
    std::vector<fs::path> candidates;

    const char* env = std::getenv("PS4DL_ASSETS");
    if (env && *env)
        candidates.emplace_back(env);

    if (argv0 && *argv0) {
        const fs::path exe = fs::absolute(fs::path(argv0), ec);
        if (!ec && !exe.parent_path().empty()) {
            candidates.push_back(exe.parent_path() / "assets");
            candidates.push_back(exe.parent_path() / ".." / "assets");
        }
    }

    const fs::path cwd = fs::current_path(ec);
    if (!ec) {
        candidates.push_back(cwd / "assets");
        candidates.push_back(cwd / ".." / "assets");
    }

    for (const auto& c : candidates) {
        if (fs::is_regular_file(c / "theme.json", ec)) return fs::canonical(c, ec);
    }
    for (const auto& c : candidates) {
        if (fs::is_directory(c, ec)) return fs::canonical(c, ec);
    }
    return {};
}

void print_help() {
    std::cout <<
        "ps4dl " << kVersion << " - PS4 download manager with a live download screen\n"
        "\n"
        "usage:\n"
        "  ps4dl get <url|file> [target]        download, shows the download screen\n"
        "  ps4dl demo                           animated demo (no network needed)\n"
        "  ps4dl pkg info    <file.pkg>         package header\n"
        "  ps4dl pkg list    <file.pkg>         entry table\n"
        "  ps4dl pkg extract <file.pkg> [dir]   dump every entry\n"
        "  ps4dl art [dir]                      export ICON0.PNG / PIC1.PNG\n"
        "  ps4dl theme                          print the active palette\n"
        "  ps4dl banner <text>                  render text with the built-in font\n"
        "\n"
        "notes:\n"
        "  * http:// and file:// are handled natively, https:// goes through curl\n"
        "  * partial data stays in <target>.part - rerun the same command to resume\n"
        "  * ctrl-c stops the transfer and keeps the partial file\n";
}

// ---------------------------------------------------------------------------
//  get
// ---------------------------------------------------------------------------
struct Shared {
    std::mutex      m;
    ViewState       v;
    bool            finished = false;
};

int cmd_get(const std::string& url, std::string target) {
    if (target.empty()) target = name_from_url(url);

    const Theme theme = Theme::load(g_assets / "theme.json");

    Shared shared;
    {
        std::lock_guard<std::mutex> lock(shared.m);
        shared.v.fileName = target;
        shared.v.source   = url;
        shared.v.target   = fs::absolute(fs::path(target)).string();
        shared.v.status   = "downloading";
    }

    const uint64_t started = now_ms();
    DownloadResult result;

    std::thread worker([&] {
        result = download(url, target, [&](const Progress& p) {
            std::lock_guard<std::mutex> lock(shared.m);
            shared.v.done  = p.done;
            shared.v.total = p.total;
            shared.v.speed = p.speed;
        }, &g_cancel);

        std::lock_guard<std::mutex> lock(shared.m);
        if (result.ok || result.cancelled) shared.v.done = result.bytes;
        shared.v.status  = result.cancelled ? "cancelled" : (result.ok ? "done" : "failed");
        shared.v.resumed = result.resumed;
        if (!result.ok && !result.err.empty()) shared.v.note = result.err;
        shared.finished = true;
    });

    Screen screen(theme);
    std::cout << term::clear() << term::hide_cursor() << std::flush;

    for (;;) {
        ViewState snapshot;
        bool done = false;
        {
            std::lock_guard<std::mutex> lock(shared.m);
            snapshot = shared.v;
            done     = shared.finished;
        }
        snapshot.elapsed = static_cast<double>(now_ms() - started) / 1000.0;
        if (snapshot.status == "done" && snapshot.total > 0) snapshot.done = snapshot.total;
        screen.draw(snapshot);
        if (done) break;
        if (g_cancel.load()) break;
        sleep_ms(100);
    }

    worker.join();
    Screen::finish();

    if (result.ok) {
        std::cout << "saved " << result.bytes << " bytes to "
                  << fs::absolute(fs::path(target)).string()
                  << (result.resumed ? "  (resumed)\n" : "\n");
        return 0;
    }

    std::cout << (result.cancelled ? "cancelled - rerun to resume\n"
                                   : "failed: " + result.err + "\n");
    return 2;
}

// ---------------------------------------------------------------------------
//  demo
// ---------------------------------------------------------------------------
int cmd_demo() {
    const std::string name = "PS4DLManager-1.2.7.pkg";
    const Theme theme = Theme::load(g_assets / "theme.json");

    Shared shared;
    {
        std::lock_guard<std::mutex> lock(shared.m);
        shared.v.fileName = name;
        shared.v.source   = "https://example.com/ps4/" + name;
        shared.v.target   = fs::absolute(fs::path("./" + name)).string();
        shared.v.status   = "downloading";
        shared.v.total    = 734003200;   // 700 MB
        shared.v.resumed  = true;
        shared.v.done     = 52428800;    // starts as if 50 MB were already there
    }

    const uint64_t started = now_ms();

    std::thread worker([&] {
        uint64_t done = 52428800;
        const uint64_t total = 734003200;
        while (done < total && !g_cancel.load()) {
            sleep_ms(100);
            const double jitter = 0.6 + 0.8 * (static_cast<double>(std::rand()) / RAND_MAX);
            done = std::min<uint64_t>(total, done + static_cast<uint64_t>(9.5 * 1024 * 1024 * jitter));
            std::lock_guard<std::mutex> lock(shared.m);
            shared.v.done  = done;
            shared.v.speed = 9.5 * 1024 * 1024 * jitter;
        }
        std::lock_guard<std::mutex> lock(shared.m);
        shared.v.done   = total;
        shared.v.speed  = 0.0;
        shared.v.status = g_cancel.load() ? "cancelled" : "done";
        shared.finished = true;
    });

    Screen screen(theme);
    std::cout << term::clear() << term::hide_cursor() << std::flush;

    for (;;) {
        ViewState snapshot;
        bool done = false;
        {
            std::lock_guard<std::mutex> lock(shared.m);
            snapshot = shared.v;
            done     = shared.finished;
        }
        snapshot.elapsed = static_cast<double>(now_ms() - started) / 1000.0;
        screen.draw(snapshot);
        if (done) break;
        sleep_ms(100);
    }

    worker.join();
    Screen::finish();
    std::cout << "demo finished (nothing was actually downloaded)\n";
    return 0;
}

// ---------------------------------------------------------------------------
//  pkg
// ---------------------------------------------------------------------------
int cmd_pkg(const std::vector<std::string>& args) {
    if (args.empty()) {
        std::cout << "usage: ps4dl pkg <info|list|extract> <file.pkg> [dir]\n";
        return 1;
    }
    const std::string sub = args[0];
    if (args.size() < 2) {
        std::cout << "usage: ps4dl pkg " << sub << " <file.pkg>\n";
        return 1;
    }

    pkg::Package package;
    std::string err;
    const fs::path file = args[1];
    if (!package.load(file, err)) {
        std::cerr << "error: " << err << "\n";
        return 2;
    }

    if (sub == "info") { pkg::print_info(package, file); return 0; }
    if (sub == "list") { pkg::print_list(package);      return 0; }

    if (sub == "extract") {
        const fs::path out = (args.size() >= 3) ? fs::path(args[2])
                                                : fs::path(file.stem().string() + "_extracted");
        pkg::print_info(package, file);
        pkg::print_list(package);
        if (!pkg::extract_all(package, out, err)) {
            std::cerr << "error: " << (err.empty() ? "nothing extracted" : err) << "\n";
            return 2;
        }
        return 0;
    }

    std::cout << "unknown pkg subcommand: " << sub << "\n";
    return 1;
}

// ---------------------------------------------------------------------------
//  art
// ---------------------------------------------------------------------------
int cmd_art(const std::string& dir) {
    const fs::path& assets = g_assets;
    if (assets.empty()) {
        std::cerr << "assets directory not found (set PS4DL_ASSETS=/path/to/assets)\n";
        return 2;
    }

    const fs::path icon = assets / "icon.png";
    const fs::path back = assets / "background.png";
    if (!fs::exists(icon) || !fs::exists(back)) {
        std::cerr << "assets/icon.png and assets/background.png are both required\n";
        return 2;
    }

    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) { std::cerr << "cannot create " << dir << ": " << ec.message() << "\n"; return 2; }

    const fs::path out_icon = fs::path(dir) / "ICON0.PNG";   // PS4: 512x512
    const fs::path out_back = fs::path(dir) / "PIC1.PNG";    // PS4: 1920x1080

    fs::copy_file(icon, out_icon, fs::copy_options::overwrite_existing, ec);
    if (ec) { std::cerr << "copy failed: " << ec.message() << "\n"; return 2; }
    fs::copy_file(back, out_back, fs::copy_options::overwrite_existing, ec);
    if (ec) { std::cerr << "copy failed: " << ec.message() << "\n"; return 2; }

    std::cout << "exported launcher art to " << fs::absolute(fs::path(dir)).string() << "\n"
              << "  ICON0.PNG  512x512    " << human_size(fs::file_size(out_icon)) << "\n"
              << "  PIC1.PNG   1920x1080  " << human_size(fs::file_size(out_back)) << "\n";
    return 0;
}

// ---------------------------------------------------------------------------
//  theme / banner
// ---------------------------------------------------------------------------
void swatch(const char* name, const term::Rgb& c) {
    char hex[16];
    std::snprintf(hex, sizeof(hex), "#%02x%02x%02x", c.r, c.g, c.b);
    std::cout << "  " << term::fg(c) << "████████" << term::reset() << "  "
              << name;
    for (size_t i = std::strlen(name); i < 12; ++i) std::cout << ' ';
    std::cout << hex << "\n";
}

int cmd_theme() {
    const Theme t = Theme::load(g_assets / "theme.json");
    std::cout << "theme: " << t.name << "\n\n";
    swatch("bg",        t.bg);
    swatch("panel",     t.panel);
    swatch("border",    t.border);
    swatch("accent",    t.accent);
    swatch("accent2",   t.accent2);
    swatch("text",      t.text);
    swatch("dim",       t.dim);
    swatch("ok",        t.ok);
    swatch("warn",      t.warn);
    swatch("err",       t.err);
    swatch("bar_fill",  t.bar_fill);
    swatch("bar_empty", t.bar_empty);
    std::cout << "\nedit assets/theme.json and rebuild the screen to change these\n";
    return 0;
}

int cmd_banner(const std::string& text) {
    const Theme t = Theme::load(g_assets / "theme.json");
    const auto art = font5x7::render(text, /*wide=*/true);
    for (const auto& row : art) {
        for (char c : row) {
            if (c == '#') std::cout << term::fg(t.accent) << "██" << term::reset();
            else          std::cout << "  ";
        }
        std::cout << "\n";
    }
    return 0;
}

#ifdef PS4DL_CONSOLE
struct PhoneState { std::mutex m; Progress p; std::string status = "Ready"; bool busy = false; };
PhoneState g_phone;

void fill(SDL_Surface* s, int x, int y, int w, int h, int r, int g, int b) {
    SDL_Rect q = {x, y, w, h};
    SDL_FillRect(s, &q, SDL_MapRGB(s->format, r, g, b));
}
void text(SDL_Surface* s, const std::string& t, int x, int y, int k) {
    const std::vector<std::string> rows = font5x7::render(t, false);
    for (size_t r = 0; r < rows.size(); ++r)
        for (size_t c = 0; c < rows[r].size(); ++c)
            if (rows[r][c] == '#') fill(s, x + static_cast<int>(c) * k, y + static_cast<int>(r) * k, k, k, 255, 255, 255);
}
void panel(SDL_Surface* s, int x, int y, int w, int h) {
    fill(s, x, y, w, h, 0, 170, 255);
    fill(s, x + 5, y + 5, w - 10, h - 10, 5, 25, 75);
}

std::string local_ip() {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return "";
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    to.sin_addr.s_addr = inet_addr("8.8.8.8");
    std::string ip;
    sockaddr_in me = {};
    socklen_t len = sizeof(me);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&to), sizeof(to)) == 0 &&
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&me), &len) == 0)
        ip = inet_ntoa(me.sin_addr);
    ::close(fd);
    return ip;
}

std::string url_decode(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            out += static_cast<char>(std::strtol(in.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else out += in[i] == '+' ? ' ' : in[i];
    }
    return out;
}

void start_download(const std::string& url) {
    {
        std::lock_guard<std::mutex> lock(g_phone.m);
        if (g_phone.busy) return;
        g_phone.busy = true;
        g_phone.status = "Downloading...";
        g_phone.p = Progress();
    }
    std::thread([url] {
        const DownloadResult r = download(url, "/data/" + name_from_url(url), [](const Progress& p) {
            std::lock_guard<std::mutex> lock(g_phone.m);
            g_phone.p = p;
        }, &g_cancel);
        std::lock_guard<std::mutex> lock(g_phone.m);
        g_phone.busy = false;
        g_phone.status = r.ok ? "Complete" : "Failed";
        if (r.ok) g_phone.p.done = g_phone.p.total = r.bytes;
        g_phone.p.speed = 0;
    }).detach();
}

// Small web page for the phone: paste a link, tap Get.
void serve_phone() {
    const int srv = ::socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) return;
    const int yes = 1;
    ::setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(8130);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(srv, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0 || ::listen(srv, 4) != 0) {
        ::close(srv);
        return;
    }
    for (;;) {
        const int fd = ::accept(srv, nullptr, nullptr);
        if (fd < 0) { sleep_ms(100); continue; }
        timeval tv = {};
        tv.tv_sec = 5;
        ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        std::string req;
        char buf[2048];
        while (req.find("\r\n") == std::string::npos && req.size() < 16384) {
            const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, static_cast<size_t>(n));
        }
        const size_t q = req.find("GET /get?u="), end = req.find(" HTTP/");
        if (q == 0 && end != std::string::npos) start_download(url_decode(req.substr(11, end - 11)));
        const std::string page =
            "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
            "<meta name=viewport content='width=device-width'><h2>PS4DL</h2>"
            "<form action=/get><input name=u placeholder='http://...' style='width:90%'>"
            "<p><button>Get</button></form>";
        ::send(fd, page.data(), page.size(), 0);
        ::close(fd);
    }
}

void run_console_screen() {
    std::signal(SIGPIPE, SIG_IGN);
    SDL_SetMainReady();
    SDL_Window* window = nullptr;
    if (SDL_Init(SDL_INIT_VIDEO) == 0)
        window = SDL_CreateWindow("PS4DL", SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, 1920, 1080, 0);
    SDL_Surface* screen = window ? SDL_GetWindowSurface(window) : nullptr;
    if (!screen) for (;;) sleep_ms(1000);   // never exit a PS4 app from main

    SDL_Surface* bg = nullptr;
    if (SDL_Surface* raw = SDL_LoadBMP("/app0/assets/background.bmp")) {
        bg = SDL_ConvertSurface(raw, screen->format, 0);
        SDL_FreeSurface(raw);
    }
    const std::string ip = local_ip();
    const std::string address = ip.empty() ? "" : "http://" + ip + ":8130";
    const qr::Matrix code = address.empty() ? qr::Matrix() : qr::encode(address);
    std::thread(serve_phone).detach();

    for (;;) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {}
        Progress p;
        std::string status;
        {
            std::lock_guard<std::mutex> lock(g_phone.m);
            p = g_phone.p;
            status = g_phone.status;
        }
        if (bg) SDL_BlitScaled(bg, nullptr, screen, nullptr);
        else fill(screen, 0, 0, 1920, 1080, 10, 60, 160);

        panel(screen, 1465, 38, 210, 72);  text(screen, "SETTINGS", 1490, 60, 4);
        panel(screen, 1695, 38, 185, 72);  text(screen, "HOME", 1740, 60, 4);

        panel(screen, 42, 340, 265, 265);
        fill(screen, 62, 360, 225, 225, 255, 255, 255);
        if (code.size > 0) {
            const int cell = 215 / (code.size + 2);
            const int off = (225 - code.size * cell) / 2;
            for (int y = 0; y < code.size; ++y)
                for (int x = 0; x < code.size; ++x)
                    if (code.at(x, y)) fill(screen, 62 + off + x * cell, 360 + off + y * cell, cell, cell, 0, 0, 0);
        }
        text(screen, address.empty() ? "NO NETWORK" : address, 42, 625, 4);

        panel(screen, 332, 362, 795, 235);
        fill(screen, 405, 390, 16, 30, 255, 255, 255);     // download arrow
        for (int i = 0; i < 20; ++i) fill(screen, 393 + i, 420 + i, 40 - 2 * i, 1, 255, 255, 255);
        fill(screen, 390, 446, 46, 7, 255, 255, 255);
        text(screen, status, 490, 400, 7);

        const double part = p.total ? std::min(1.0, static_cast<double>(p.done) / p.total) : 0.0;
        fill(screen, 360, 475, 590, 40, 0, 120, 210);
        fill(screen, 364, 479, 582, 32, 5, 20, 60);
        fill(screen, 364, 479, static_cast<int>(582 * part), 32, 40, 220, 255);
        text(screen, std::to_string(static_cast<int>(part * 100)) + "%", 980, 474, 6);
        text(screen, human_size(p.done) + " / " + (p.total ? human_size(p.total) : std::string("--")), 365, 545, 4);
        text(screen, "SPEED: " + human_size(static_cast<uint64_t>(p.speed)) + "/s", 815, 545, 3);

        panel(screen, 40, 965, 1840, 90);
        text(screen, "@PlayStationps4as", 655, 988, 6);

        SDL_UpdateWindowSurface(window);
        SDL_Delay(100);
    }
}
#endif

}  // namespace

// ===========================================================================
int main(int argc, char** argv) {
    g_assets = find_assets(argc > 0 ? argv[0] : nullptr);
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    std::vector<std::string> args(argv + (argc > 0 ? 1 : 0), argv + argc);
#ifdef PS4DL_CONSOLE
    if (args.empty()) run_console_screen();   // never returns
#else
    if (args.empty()) { print_help(); return 0; }
#endif

    const std::string cmd = args[0];

    if (cmd == "-h" || cmd == "--help" || cmd == "help") { print_help(); return 0; }
    if (cmd == "-v" || cmd == "--version" || cmd == "version") {
        std::cout << "ps4dl " << kVersion << "\n";
        return 0;
    }

    if (cmd == "get") {
        if (args.size() < 2) { std::cout << "usage: ps4dl get <url|file> [target]\n"; return 1; }
        return cmd_get(args[1], args.size() >= 3 ? args[2] : std::string());
    }
    if (cmd == "demo")   return cmd_demo();
    if (cmd == "pkg")    return cmd_pkg(std::vector<std::string>(args.begin() + 1, args.end()));
    if (cmd == "art")    return cmd_art(args.size() >= 2 ? args[1] : "artwork");
    if (cmd == "theme")  return cmd_theme();
    if (cmd == "banner") return cmd_banner(args.size() >= 2 ? args[1] : "PS4DL");

    std::cout << "unknown command: " << cmd << "\n\n";
    print_help();
    return 1;
}
