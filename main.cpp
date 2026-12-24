#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include <orbis/libkernel.h>
#include <orbis/SystemService.h>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <csignal>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <cstdio>
#include <thread>
#include <mutex>
#include <atomic>
#include <string>
#include <vector>
#include "qrcodegen.hpp"

struct OrbisBgftInitParams { void* heap; size_t heapSize; };
struct OrbisBgftDownloadParam {
    int userId; int entitlementType;
    const char *id, *contentUrl, *contentExUrl, *contentName, *iconPath, *skuId;
    int option;
    const char *playgoScenarioId, *releaseDate, *packageType, *packageSubType;
    unsigned long packageSize;
};
static const int ORBIS_BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM = 0x10000;

static const int PORT = 12800;
static std::vector<std::string> queue;
static std::mutex queueLock;
static std::string manifest;            // ملف وصف التنزيل الذي يقرأه نظام PS4
static std::mutex manifestLock;

struct BgftProgress {
    unsigned int bits; int errorResult;
    unsigned long length, transferred, lengthTotal, transferredTotal;
    unsigned int numIndex, numTotal, restSec, restSecTotal;
    int preparingPercent, localCopyPercent;
    char spare[64];
};
static std::atomic<int> gTask(-1);
static std::atomic<int> gState(0);   // 0 انتظار، 1 فحص، 2 تحميل، 3 اكتمل، 4 فشل
static std::string gName;
static std::mutex nameLock;
static std::atomic<int> gCmd(0);   // 'p' إيقاف مؤقت، 'r' استئناف، 'x' إلغاء
static int (*gPause)(int), (*gResume)(int), (*gStop)(int), (*gRemove)(int);
static std::vector<unsigned char> gIcon;   // صورة icon0.png
static std::atomic<int> gIconVer(0);
static void setIcon(const std::vector<unsigned char>& d) {
    std::lock_guard<std::mutex> lock(nameLock);
    gIcon = d;
    gIconVer++;
}
static void setName(const std::string& n) {
    std::lock_guard<std::mutex> lock(nameLock);
    gName = n;
}
static int (*gProgress)(int, BgftProgress*) = nullptr;

// إشعار على شاشة PS4 لمعرفة أين يتوقف التطبيق
static void notify(const char* text) {
    OrbisNotificationRequest n;
    memset(&n, 0, sizeof(n));
    n.targetId = -1;
    snprintf(n.message, sizeof(n.message), "XKPS: %s", text);
    sceKernelSendNotificationRequest(0, &n, sizeof(n), 0);
}

static int fail(const char* step) {
    char msg[256];
    snprintf(msg, sizeof(msg), "%s failed: %s", step, SDL_GetError());
    notify(msg);
    sleep(10);
    return 1;
}

static void box(SDL_Renderer* r, int x, int y, int w, int h, int R, int G, int B) {
    SDL_Rect rc = {x, y, w, h};
    SDL_SetRenderDrawColor(r, R, G, B, 255);
    SDL_RenderFillRect(r, &rc);
}

// خط 5x7 مع تنعيم الحواف المائلة
static void text(SDL_Renderer* r, int x, int y, int px, const std::string& t) {
    static const struct { char ch; unsigned char col[5]; } glyphs[] = {
        {' ', {0x00, 0x00, 0x00, 0x00, 0x00}},
        {'%', {0x23, 0x13, 0x08, 0x64, 0x62}},
        {'-', {0x08, 0x08, 0x08, 0x08, 0x08}},
        {'.', {0x00, 0x60, 0x60, 0x00, 0x00}},
        {'/', {0x20, 0x10, 0x08, 0x04, 0x02}},
        {':', {0x00, 0x36, 0x36, 0x00, 0x00}},
        {'0', {0x3E, 0x51, 0x49, 0x45, 0x3E}},
        {'1', {0x00, 0x42, 0x7F, 0x40, 0x00}},
        {'2', {0x42, 0x61, 0x51, 0x49, 0x46}},
        {'3', {0x21, 0x41, 0x45, 0x4B, 0x31}},
        {'4', {0x18, 0x14, 0x12, 0x7F, 0x10}},
        {'5', {0x27, 0x45, 0x45, 0x45, 0x39}},
        {'6', {0x3C, 0x4A, 0x49, 0x49, 0x30}},
        {'7', {0x01, 0x71, 0x09, 0x05, 0x03}},
        {'8', {0x36, 0x49, 0x49, 0x49, 0x36}},
        {'9', {0x06, 0x49, 0x49, 0x29, 0x1E}},
        {'A', {0x7E, 0x11, 0x11, 0x11, 0x7E}},
        {'B', {0x7F, 0x49, 0x49, 0x49, 0x36}},
        {'C', {0x3E, 0x41, 0x41, 0x41, 0x22}},
        {'D', {0x7F, 0x41, 0x41, 0x22, 0x1C}},
        {'E', {0x7F, 0x49, 0x49, 0x49, 0x41}},
        {'F', {0x7F, 0x09, 0x09, 0x09, 0x01}},
        {'G', {0x3E, 0x41, 0x49, 0x49, 0x7A}},
        {'H', {0x7F, 0x08, 0x08, 0x08, 0x7F}},
        {'I', {0x00, 0x41, 0x7F, 0x41, 0x00}},
        {'J', {0x20, 0x40, 0x41, 0x3F, 0x01}},
        {'K', {0x7F, 0x08, 0x14, 0x22, 0x41}},
        {'L', {0x7F, 0x40, 0x40, 0x40, 0x40}},
        {'M', {0x7F, 0x02, 0x0C, 0x02, 0x7F}},
        {'N', {0x7F, 0x04, 0x08, 0x10, 0x7F}},
        {'O', {0x3E, 0x41, 0x41, 0x41, 0x3E}},
        {'P', {0x7F, 0x09, 0x09, 0x09, 0x06}},
        {'Q', {0x3E, 0x41, 0x51, 0x21, 0x5E}},
        {'R', {0x7F, 0x09, 0x19, 0x29, 0x46}},
        {'S', {0x46, 0x49, 0x49, 0x49, 0x31}},
        {'T', {0x01, 0x01, 0x7F, 0x01, 0x01}},
        {'U', {0x3F, 0x40, 0x40, 0x40, 0x3F}},
        {'V', {0x1F, 0x20, 0x40, 0x20, 0x1F}},
        {'W', {0x3F, 0x40, 0x38, 0x40, 0x3F}},
        {'X', {0x63, 0x14, 0x08, 0x14, 0x63}},
        {'Y', {0x07, 0x08, 0x70, 0x08, 0x07}},
        {'Z', {0x61, 0x51, 0x49, 0x45, 0x43}}};
    for (char ch : t) {
        if (ch >= 'a' && ch <= 'z') ch -= 32;
        for (const auto& g : glyphs) {
            if (g.ch != ch) continue;
            auto on = [&g](int cx, int cy) {
                return cx >= 0 && cx < 5 && cy >= 0 && cy < 7 && (g.col[cx] >> cy & 1);
            };
            for (int cx = 0; cx < 5; cx++)
                for (int cy = 0; cy < 7; cy++) {
                    if (!on(cx, cy)) continue;
                    box(r, x + cx * px, y + cy * px, px, px, 255, 255, 255);
                    for (int d = -1; d <= 1; d += 2)
                        if (on(cx + d, cy + 1) && !on(cx + d, cy) && !on(cx, cy + 1))
                            box(r, x + cx * px + d * px / 2, y + cy * px + px / 2,
                                px, px, 255, 255, 255);
                }
        }
        x += 6 * px;
    }
}

static std::string localIp() {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    sockaddr_in a = {}, me = {};
    a.sin_family = AF_INET; a.sin_port = htons(53);
    a.sin_addr.s_addr = inet_addr("8.8.8.8");
    socklen_t n = sizeof(me);
    char buf[32] = "";
    if (s >= 0 && connect(s, (sockaddr*)&a, sizeof(a)) == 0 &&
        getsockname(s, (sockaddr*)&me, &n) == 0)
        inet_ntop(AF_INET, &me.sin_addr, buf, sizeof(buf));
    if (s >= 0) close(s);
    return buf;
}

static int startServer() {
    int s = socket(AF_INET, SOCK_STREAM, 0), on = 1;
    if (s < 0) return -1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    sockaddr_in a = {};
    a.sin_family = AF_INET; a.sin_port = htons(PORT);
    if (bind(s, (sockaddr*)&a, sizeof(a)) || listen(s, 4)) { close(s); return -1; }
    return s;
}

static int hexVal(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    c |= 32;
    return (c >= 'a' && c <= 'f') ? c - 'a' + 10 : -1;
}

static std::string decode(const std::string& in) {
    std::string out;
    for (size_t i = 0; i < in.size(); i++) {
        if (in[i] == '%' && i + 2 < in.size() && hexVal(in[i+1]) >= 0 && hexVal(in[i+2]) >= 0) {
            out += char(hexVal(in[i+1]) * 16 + hexVal(in[i+2]));
            i += 2;
        } else out += in[i] == '+' ? ' ' : in[i];
    }
    return out;
}

template <typename F>
static bool symbol(int module, const char* name, F& fn) {
    void* addr = nullptr;
    if (sceKernelDlsym(module, name, &addr) != 0 || !addr) return false;
    fn = reinterpret_cast<F>(addr);
    return true;
}

static int loadModule(const char* file);

static int (*hConn)(int, const char*, int);
static int (*hReq)(int, int, const char*, uint64_t);
static int (*hSend)(int, const void*, size_t);
static int (*hStatus)(int, int*);
static int (*hLength)(int, int*, uint64_t*);
static int (*hRead)(int, void*, size_t);
static int (*hHeader)(int, const char*, const char*, uint32_t);
static int (*hDelReq)(int);
static int (*hDelConn)(int);
static int hTemplate = -1;

static bool httpInit() {
    if (hTemplate >= 0) return true;
    int net = loadModule("libSceNet.sprx"), ssl = loadModule("libSceSsl.sprx"),
        http = loadModule("libSceHttp.sprx");
    int (*pool)(const char*, int, int);
    int (*sslInit)(size_t);
    int (*init)(int, int, size_t);
    int (*tmpl)(int, const char*, int, int);
    if (!symbol(net, "sceNetPoolCreate", pool) || !symbol(ssl, "sceSslInit", sslInit) ||
        !symbol(http, "sceHttpInit", init) || !symbol(http, "sceHttpCreateTemplate", tmpl) ||
        !symbol(http, "sceHttpCreateConnectionWithURL", hConn) ||
        !symbol(http, "sceHttpCreateRequestWithURL", hReq) ||
        !symbol(http, "sceHttpSendRequest", hSend) ||
        !symbol(http, "sceHttpGetStatusCode", hStatus) ||
        !symbol(http, "sceHttpGetResponseContentLength", hLength) ||
        !symbol(http, "sceHttpReadData", hRead) ||
        !symbol(http, "sceHttpAddRequestHeader", hHeader) ||
        !symbol(http, "sceHttpDeleteRequest", hDelReq) ||
        !symbol(http, "sceHttpDeleteConnection", hDelConn)) return false;
    int mem = pool("xkps", 64 * 1024, 0);
    int ctx = sslInit(512 * 1024);
    int lib = init(mem, ctx, 512 * 1024);
    if (mem < 0 || ctx < 0 || lib < 0) return false;
    hTemplate = tmpl(lib, "XKPS", 2, 1);
    return hTemplate >= 0;
}

// method: 0 = GET, 2 = HEAD
static std::string request(const std::string& url, int method, long long* size,
                           unsigned char* out, size_t want,
                           unsigned long long from = 0) {
    static std::mutex httpLock;
    std::lock_guard<std::mutex> guard(httpLock);
    if (!httpInit()) return "http init failed";
    int c = hConn(hTemplate, url.c_str(), 0);
    if (c < 0) return "connect failed";
    int q = hReq(c, method, url.c_str(), 0);
    std::string result = "request failed";
    if (q >= 0) {
        if (out) {
            std::string range = "bytes=" + std::to_string(from) + "-" + std::to_string(from + want - 1);
            hHeader(q, "Range", range.c_str(), 0);
        }
        int ret = hSend(q, nullptr, 0), code = 0;
        if (ret < 0) {
            char m[48];
            snprintf(m, sizeof(m), "send failed 0x%08X", (unsigned)ret);
            result = m;
        } else if (hStatus(q, &code) < 0 || (code != 206 && (code != 200 || from != 0))) {
            result = "server code " + std::to_string(code);
        } else {
            result = "OK";
            if (size) {
                int kind = -1;
                uint64_t len = 0;
                *size = (hLength(q, &kind, &len) >= 0 && kind == 0) ? (long long)len : 0;
            }
            size_t got = 0;
            while (out && got < want) {
                int n = hRead(q, out + got, want - got);
                if (n <= 0) break;
                got += n;
            }
            if (out && got < want) result = "short read";
        }
        hDelReq(q);
    }
    hDelConn(c);
    return result;
}

static std::string checkLink(const std::string& url, long long& size) {
    if (url.compare(0, 7, "http://") != 0 && url.compare(0, 8, "https://") != 0) return "bad link";
    for (unsigned char ch : url) if (ch <= 32) return "bad link (spaces)";
    std::string r = request(url, 2, &size, nullptr, 0);
    if (r != "OK") return r;
    std::string file = url.substr(0, url.find('?'));
    file = decode(file.substr(file.rfind('/') + 1));
    return "OK " + file.substr(0, 200) + " - " + std::to_string(size / 1048576) + " MB";
}

static bool readPkgHeader(const std::string& url, unsigned char (&out)[4096]) {
    return request(url, 0, nullptr, out, 4096) == "OK";
}

static int loadModule(const char* file) {
    std::string path = std::string("/system/common/lib/") + file;
    int h = sceKernelLoadStartModule(path.c_str(), 0, NULL, 0, NULL, NULL);
    if (h > 0) return h;
    // داخل الـ sandbox يكون المسار تحت كلمة عشوائية
    const char* (*word)() = nullptr;
    if (symbol(0x2001, "sceKernelGetFsSandboxRandomWord", word)) {
        path = std::string("/") + word() + "/common/lib/" + file;
        h = sceKernelLoadStartModule(path.c_str(), 0, NULL, 0, NULL, NULL);
    }
    return h;
}

static unsigned int be32(const unsigned char* p) {
    return ((unsigned)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}
static unsigned int le32(const unsigned char* p) {
    return ((unsigned)p[3] << 24) | (p[2] << 16) | (p[1] << 8) | p[0];
}

// يقرأ اسم اللعبة من param.sfo داخل ملف PKG
static std::string pkgTitle(const std::string& url, const unsigned char* h) {
    static unsigned char t[8192], f[4096];
    unsigned int count = be32(h + 0x10), table = be32(h + 0x18);
    if (count == 0 || count > 256) return "";
    if (request(url, 0, nullptr, t, count * 32, table) != "OK") return "";
    for (unsigned int i = 0; i < count; i++) {
        const unsigned char* e = t + i * 32;
        if (be32(e) != 0x1000) continue;
        unsigned int off = be32(e + 16), len = be32(e + 20);
        if (len < 20 || len > sizeof(f)) return "";
        if (request(url, 0, nullptr, f, len, off) != "OK" || memcmp(f, "\0PSF", 4) != 0) return "";
        unsigned int keys = le32(f + 8), data = le32(f + 12), n = le32(f + 16);
        for (unsigned int k = 0; k < n && 20 + (k + 1) * 16 <= len; k++) {
            const unsigned char* x = f + 20 + k * 16;
            unsigned int key = keys + (x[0] | (x[1] << 8)), size = le32(x + 4), at = data + le32(x + 12);
            if (key + 6 <= len && memcmp(f + key, "TITLE", 6) == 0 && at < len && size <= len - at)
                return std::string((const char*)f + at, strnlen((const char*)f + at, size));
        }
    }
    return "";
}

static void loadIcon(const std::string& url, const unsigned char* h) {
    static unsigned char t[8192];
    unsigned int count = be32(h + 0x10), table = be32(h + 0x18);
    if (count == 0 || count > 256) return;
    if (request(url, 0, nullptr, t, count * 32, table) != "OK") return;
    for (unsigned int i = 0; i < count; i++) {
        const unsigned char* e = t + i * 32;
        if (be32(e) != 0x1200) continue;
        unsigned int off = be32(e + 16), len = be32(e + 20);
        if (len == 0 || len > 2 * 1024 * 1024) return;
        std::vector<unsigned char> d(len);
        if (request(url, 0, nullptr, d.data(), len, off) == "OK") setIcon(d);
        return;
    }
}

static std::string hexError(const char* step, int code) {
    char msg[128];
    snprintf(msg, sizeof(msg), "install: %s failed 0x%08X", step, (unsigned)code);
    return msg;
}

// يسجّل مهمة تنزيل وتثبيت لدى نظام PS4 (نفس طريقة Remote Package Installer)
static std::string install(const std::string& url, long long size) {
    static unsigned char h[4096];
    if (!readPkgHeader(url, h)) return "install: cannot read PKG header";
    if (memcmp(h, "\x7f" "CNT", 4) != 0) return "install: not a PKG file";
    // إذا السيرفر ما أرسل الحجم ناخذه من ترويسة PKG
    if (size <= 0)
        size = ((long long)be32(h + 0x430) << 32) | be32(h + 0x434);
    if (size <= 0) return "install: unknown size";
    std::string name = pkgTitle(url, h);
    if (!name.empty()) setName(name);
    loadIcon(url, h);
    int type = (h[0x74] << 24) | (h[0x75] << 16) | (h[0x76] << 8) | h[0x77];
    if (type != 0x1A) return "install: only apps and games (GD) for now";
    static char contentId[37], title[37];
    memcpy(contentId, h + 0x40, 36);
    memcpy(title, contentId, 36);
    char digest[65];
    for (int i = 0; i < 32; i++) snprintf(digest + i * 2, 3, "%02X", h[0xFE0 + i]);

    std::string safeUrl;
    for (char c : url) {
        if (c == '"' || c == '\\') return "install: bad characters in link";
        safeUrl += c;
    }
    {
        std::lock_guard<std::mutex> lock(manifestLock);
        std::string n = std::to_string(size);
        manifest = "{\"originalFileSize\":" + n + ",\"packageDigest\":\"" + digest +
                   "\",\"numberOfSplitFiles\":1,\"pieces\":[{\"url\":\"" + safeUrl +
                   "\",\"fileOffset\":0,\"fileSize\":" + n +
                   ",\"hashValue\":\"0000000000000000000000000000000000000000\"}]}";
    }

    int util = loadModule("libSceAppInstUtil.sprx");
    if (util <= 0) return hexError("load AppInstUtil", util);
    int bgft = loadModule("libSceBgft.sprx");
    if (bgft <= 0) return hexError("load Bgft", bgft);
    int users = loadModule("libSceUserService.sprx");
    if (users <= 0) return hexError("load UserService", users);

    int (*appInit)() = nullptr;
    int (*bgftInit)(OrbisBgftInitParams*) = nullptr;
    int (*reg)(OrbisBgftDownloadParam*, int*) = nullptr;
    int (*start)(int) = nullptr;
    int (*userInit)(void*) = nullptr;
    int (*getUser)(int*) = nullptr;
    if (!symbol(util, "sceAppInstUtilInitialize", appInit) ||
        !symbol(bgft, "sceBgftServiceInit", bgftInit) ||
        !symbol(bgft, "sceBgftServiceDownloadRegisterTask", reg) ||
        !symbol(bgft, "sceBgftServiceIntDownloadStartTask", start) ||
        !symbol(users, "sceUserServiceInitialize", userInit) ||
        !symbol(users, "sceUserServiceGetForegroundUser", getUser))
        return "install: missing system function";

    static bool ready = false;
    if (!ready) {
        int ret = appInit();
        if (ret) return hexError("AppInstUtil init", ret);
        static OrbisBgftInitParams init;
        memset(&init, 0, sizeof(init));
        init.heapSize = 1024 * 1024;
        init.heap = static_cast<decltype(init.heap)>(calloc(1, 1024 * 1024));
        ret = bgftInit(&init);
        if (ret) return hexError("Bgft init", ret);
        userInit(nullptr);   // قد يكون مهيأ من قبل
        ready = true;
    }

    int user = 0;
    int ret = getUser(&user);
    if (ret) return hexError("get user", ret);

    static std::string link;
    link = "http://" + localIp() + ":" + std::to_string(PORT) + "/m.json";
    OrbisBgftDownloadParam params;
    memset(&params, 0, sizeof(params));
    params.entitlementType = 5;
    params.userId = user;
    params.id = contentId;
    params.contentUrl = link.c_str();
    params.contentName = title;
    params.iconPath = "";
    params.playgoScenarioId = "0";
    params.option = ORBIS_BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM;
    params.packageType = "PS4GD";
    params.packageSubType = "";
    params.packageSize = size;

    int task = -1;
    ret = reg(&params, &task);
    if ((unsigned)ret == 0x80990088u) return "install: already installed";
    if (ret) return hexError("register", ret);
    ret = start(task);
    if (ret) return hexError("start", ret);
    if (!symbol(bgft, "sceBgftServiceDownloadGetProgress", gProgress))
        symbol(bgft, "sceBgftServiceIntDownloadGetProgress", gProgress);
    if (!symbol(bgft, "sceBgftServiceDownloadPauseTask", gPause))
        symbol(bgft, "sceBgftServiceIntDownloadPauseTask", gPause);
    if (!symbol(bgft, "sceBgftServiceDownloadResumeTask", gResume))
        symbol(bgft, "sceBgftServiceIntDownloadResumeTask", gResume);
    if (!symbol(bgft, "sceBgftServiceDownloadStopTask", gStop))
        symbol(bgft, "sceBgftServiceIntDownloadStopTask", gStop);
    if (!symbol(bgft, "sceBgftServiceDownloadUnregisterTask", gRemove))
        symbol(bgft, "sceBgftServiceIntDownloadUnregisterTask", gRemove);
    gTask = task;
    return "install started - check Notifications";
}

static void cancelTask() {
    int task = gTask, state = gState;
    if (task >= 0 && (state == 2 || state == 5)) {
        int a = gStop ? gStop(task) : -1;
        int b = gRemove ? gRemove(task) : -1;
        if (a && b) notify("cancel failed - use Notifications");
    }
    gTask = -1;
    gState = 0;
}

static void command(int c) {
    int task = gTask, state = gState;
    if (c == 'x') cancelTask();
    else if (c == 'p' && state == 2 && task >= 0) {
        if (gPause && gPause(task) == 0) gState = 5;
        else notify("pause failed");
    } else if (c == 'r' && state == 5 && task >= 0) {
        if (gResume && gResume(task) == 0) gState = 2;
        else notify("resume failed");
    }
}

static void checker() {
    for (;;) {
        int c = gCmd.exchange(0);
        if (c) command(c);
        std::string url;
        {
            std::lock_guard<std::mutex> lock(queueLock);
            if (!queue.empty()) { url = queue.back(); queue.clear(); }
        }
        if (url.empty()) { usleep(200000); continue; }
        cancelTask();   // الرابط الجديد يلغي القديم
        long long size = 0;
        std::string file = url.substr(0, url.find('?'));
        setName(decode(file.substr(file.rfind('/') + 1)));
        gTask = -1;
        setIcon(std::vector<unsigned char>());
        gState = 1;
        std::string result = checkLink(url, size);
        notify(result.c_str());
        if (result.compare(0, 3, "OK ") == 0) {
            std::string answer = install(url, size);
            notify(answer.c_str());
            if (gTask >= 0) gState = 2;
            else { setName(answer); gState = 4; }
        } else { setName(result); gState = 4; }
    }
}

static void serve(int server) {
    int c = accept(server, nullptr, nullptr);
    if (c < 0) { usleep(100000); return; }
    timeval tv = {1, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    std::string req;
    char buf[1024];
    while (req.size() < 8192 && req.find("\r\n\r\n") == std::string::npos) {
        int n = recv(c, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, n);
    }
    bool head = req.compare(0, 12, "HEAD /m.json") == 0;
    if (head || req.compare(0, 11, "GET /m.json") == 0) {
        std::string out;
        {
            std::lock_guard<std::mutex> lock(manifestLock);
            out = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: " +
                  std::to_string(manifest.size()) + "\r\nConnection: close\r\n\r\n";
            if (!head) out += manifest;
        }
        send(c, out.data(), out.size(), 0);
        close(c);
        return;
    }
    std::string msg;
    const std::string back = "HTTP/1.1 303 See Other\r\nLocation: /\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    if (req.compare(0, 8, "GET /?c=") == 0 && req.size() > 8) {
        gCmd = req[8];
        send(c, back.data(), back.size(), 0);
        close(c);
        return;
    }
    if (req.compare(0, 7, "GET /?u") == 0) {
        size_t a = req.find('='), b = req.find(' ', 4);
        if (a != std::string::npos && b != std::string::npos && b > a) {
            std::string url = decode(req.substr(a + 1, b - a - 1));
            unsigned char head[4096];
            std::string why = "bad link";
            if (url.compare(0, 4, "http") == 0)
                why = request(url, 0, nullptr, head, sizeof(head));
            if (why == "OK" && memcmp(head, "\x7f" "CNT", 4) != 0) why = "not a PKG file";
            if (why == "OK") {
                std::lock_guard<std::mutex> lock(queueLock);
                queue.clear();
                queue.push_back(url);
                send(c, back.data(), back.size(), 0);
                close(c);
                return;
            }
            msg = "<p style='color:#f55'>مرفوض: الرابط مو ملف PKG مباشر (" + why + ")</p>";
        }
    }
    std::string page =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\n\r\n"
        "<!doctype html><html dir=rtl><meta name=viewport content='width=device-width'>"
        "<body style='background:#000;color:#3f6;font-family:sans-serif;padding:24px'>"
        "<h1>XKPS</h1><form><input name=u type=url required placeholder='ضع هنا رابط PKG' "
        "style='width:100%;padding:14px' dir=ltr><button style='width:100%;padding:14px;margin-top:12px'>"
        "إرسال</button></form>" + msg +
        "<p><a style='color:#fff;font-size:22px' href='/?c=p'>⏸ إيقاف مؤقت</a></p>"
        "<p><a style='color:#fff;font-size:22px' href='/?c=r'>▶ استئناف</a></p>"
        "<p><a style='color:#f55;font-size:22px' href='/?c=x'>✖ إلغاء التحميل</a></p>";
    send(c, page.data(), page.size(), 0);
    close(c);
}

int main(int, char**) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);
    notify("1 start");
    if (SDL_Init(SDL_INIT_VIDEO) != 0) return fail("SDL_Init");
    SDL_Window* win = SDL_CreateWindow("XKPS", SDL_WINDOWPOS_CENTERED,
                                       SDL_WINDOWPOS_CENTERED, 1920, 1080, 0);
    if (!win) return fail("CreateWindow");
    SDL_Renderer* r = SDL_CreateSoftwareRenderer(SDL_GetWindowSurface(win));
    if (!r) return fail("CreateRenderer");

    // أول فريم ثم إخفاء شاشة البداية، قبل أي شيء آخر
    box(r, 0, 0, 1920, 1080, 0, 40, 10);
    SDL_RenderPresent(r);
    SDL_UpdateWindowSurface(win);
    sceSystemServiceHideSplashScreen();
    notify("2 screen ok");
    IMG_Init(IMG_INIT_PNG);
    SDL_Surface* img = SDL_LoadBMP("/app0/assets/images/logo.bmp");
    SDL_Texture* logo = img ? SDL_CreateTextureFromSurface(r, img) : nullptr;
    if (img) SDL_FreeSurface(img);
    if (!logo) notify((std::string("logo error: ") + SDL_GetError()).c_str());

    notify("3 logo done");

    int server = startServer();
    std::string ip = localIp();
    bool online = server >= 0 && !ip.empty();
    // accept() blocks, so the server runs on its own thread
    if (server >= 0) std::thread([server] { for (;;) serve(server); }).detach();
    notify(online ? "4 network ok" : "4 network failed");
    std::thread(checker).detach();
    using qrcodegen::QrCode;
    const std::string link = "http://" + ip + ":" + std::to_string(PORT) + "/";
    const QrCode qr = QrCode::encodeText(link.c_str(), QrCode::Ecc::MEDIUM);
    const int s = 600 / (qr.getSize() + 8), size = qr.getSize() * s;
    const int qx = 1500 - size / 2, qy = 540 - size / 2;

    Uint32 frame = 0, lastPoll = 0;
    int shownTask = -1;
    unsigned long done = 0, total = 0;
    double speed = 0, shown = 0;
    SDL_Texture* icon = nullptr;
    int iconVer = 0;
    while (true) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {}
        Uint32 now = SDL_GetTicks();
        frame++;
        box(r, 0, 0, 1920, 1080, 0, 0, 0);
        if (logo) {
            SDL_Rect d = {360, 40, 420, 420};
            SDL_RenderCopy(r, logo, nullptr, &d);
        }
        int task = gTask, state = gState;
        if (task != shownTask) { shownTask = task; done = total = 0; speed = 0; shown = 0; lastPoll = now; }
        if (gIconVer != iconVer) {
            std::lock_guard<std::mutex> lock(nameLock);
            iconVer = gIconVer;
            if (icon) { SDL_DestroyTexture(icon); icon = nullptr; }
            if (!gIcon.empty()) {
                SDL_Surface* sf = IMG_Load_RW(SDL_RWFromConstMem(gIcon.data(), gIcon.size()), 1);
                if (sf) { icon = SDL_CreateTextureFromSurface(r, sf); SDL_FreeSurface(sf); }
            }
        }
        if (state == 2 && task >= 0 && gProgress && now - lastPoll >= 1000) {
            BgftProgress p;
            memset(&p, 0, sizeof(p));
            if (gProgress(task, &p) == 0) {
                if (p.transferred >= done)
                    speed = (p.transferred - done) / 1048576.0 * 1000 / (now - lastPoll);
                done = p.transferred;
                total = p.length;
                if (p.errorResult) {
                    char m[32];
                    snprintf(m, sizeof(m), "ERROR 0x%08X", (unsigned)p.errorResult);
                    setName(m);
                    gState = 4;
                } else if (total && done >= total) {
                    gState = 3;
                    notify("download complete");
                }
            }
            lastPoll = now;
        }
        if (state != 0) {
            std::string name;
            { std::lock_guard<std::mutex> lock(nameLock); name = gName; }
            static const char* labels[] = {"", "CHECKING", "DOWNLOADING", "DONE", "FAILED", "PAUSED"};
            double pct = state == 3 ? 100 : total ? done * 100.0 / total : 0;
            if (pct > 100) pct = 100;
            shown += (pct - shown) * 0.05;   // العداد يصعد بنعومة
            if (pct - shown < 0.5) shown = pct;
            text(r, 140, 480, 5, name.substr(0, 34));
            // أيقونة وتحتها شريط رفيع مثل PS4
            SDL_Rect ir = {140, 540, 340, 340};
            box(r, ir.x, ir.y, ir.w, ir.h, 25, 40, 70);
            SDL_Texture* pic = icon ? icon : logo;
            if (pic) SDL_RenderCopy(r, pic, nullptr, &ir);
            box(r, 140, 900, 340, 26, 255, 255, 255);
            box(r, 143, 903, 334, 20, 20, 30, 60);
            int fill = (int)(328 * shown / 100);
            box(r, 146, 906, fill, 14, 0, 220, 90);
            if (state == 1 || state == 2)   // لمعة متحركة
                box(r, 146 + (frame * 5) % 300, 906, 28, 14, 180, 255, 200);
            text(r, 530, 560, 5, labels[state]);
            text(r, 530, 630, 16, std::to_string((int)shown) + "%");
            if (state == 2) {
                char line[64];
                snprintf(line, sizeof(line), "%.1f MB/S", speed);
                text(r, 530, 780, 5, line);
                snprintf(line, sizeof(line), "%lu / %lu MB", done / 1048576, total / 1048576);
                text(r, 530, 840, 4, line);
            }
        } else {
            for (int i = 0; i < 8; i++)
                box(r, 140, 500 + i * 65, 860, 48, 20, 30, 22);
        }
        if (online) {
            box(r, qx - 4 * s, qy - 4 * s, size + 8 * s, size + 8 * s, 255, 255, 255);
            for (int y = 0; y < qr.getSize(); y++)
                for (int x = 0; x < qr.getSize(); x++)
                    if (qr.getModule(x, y)) box(r, qx + x * s, qy + y * s, s, s, 0, 0, 0);
        } else {
            box(r, qx, qy, size, size, 120, 0, 0);
        }
        SDL_RenderPresent(r);
        SDL_UpdateWindowSurface(win);
        SDL_Delay(16);
    }
}
