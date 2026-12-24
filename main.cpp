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
#include "ui.h"

struct OrbisBgftInitParams { void* heap; size_t heapSize; };
struct OrbisBgftDownloadParam {
    int userId; int entitlementType;
    const char *id, *contentUrl, *contentExUrl, *contentName, *iconPath, *skuId;
    int option;
    const char *playgoScenarioId, *releaseDate, *packageType, *packageSubType;
    unsigned long packageSize;
};
static const int ORBIS_BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM = 0x10000;
static const int ORBIS_BGFT_TASK_OPT_FORCE_UPDATE = 0x8;
// للتثبيت من ملف موجود على البلي
struct OrbisBgftDownloadParamEx { OrbisBgftDownloadParam params; unsigned int slot; };

static const int PORT = 12800;
static std::vector<std::string> queue;
static std::mutex queueLock;
static std::string manifest;            // ملف وصف التنزيل الذي يقرأه نظام PS4
static std::mutex manifestLock;
// روابط اللعبة الأصلية: نظام PS4 يحمل من التطبيق، والتطبيق يحمل من الموقع
struct Source { std::string url; unsigned long long size; };
static std::vector<Source> sources;    // محمية بـ manifestLock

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
static int (*gPause)(int) = nullptr;
static int (*gResume)(int) = nullptr;
static int (*gStop)(int) = nullptr;
static int (*gRemove)(int) = nullptr;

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

static void text(SDL_Renderer* r, int x, int y, int px, const std::string& t) {
    Font& f = px >= 10 ? fontL : px >= 5 ? fontM : fontS;
    drawText(r, f, x, y - (px >= 10 ? 53 : px >= 5 ? 17 : 11), t, 255, 255, 255);
}

// مثلث ممتلئ
static void triangle(SDL_Renderer* r, int x1, int y1, int x2, int y2, int x3, int y3,
                     int R, int G, int B) {
    auto side = [](int ax, int ay, int bx, int by, int px, int py) {
        return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
    };
    for (int y = SDL_min(y1, SDL_min(y2, y3)); y <= SDL_max(y1, SDL_max(y2, y3)); y++)
        for (int x = SDL_min(x1, SDL_min(x2, x3)); x <= SDL_max(x1, SDL_max(x2, x3)); x++) {
            int a = side(x1, y1, x2, y2, x, y), b = side(x2, y2, x3, y3, x, y),
                c = side(x3, y3, x1, y1, x, y);
            if ((a >= 0 && b >= 0 && c >= 0) || (a <= 0 && b <= 0 && c <= 0))
                box(r, x, y, 1, 1, R, G, B);
        }
}

// شعار تلجرام: دائرة زرقاء وطيارة ورقية، القطر 56
static void telegramLogo(SDL_Renderer* r, int x, int y) {
    for (int dy = -28; dy < 28; dy++) {
        int w = 0;
        while ((w + 1) * (w + 1) + dy * dy <= 28 * 28) w++;
        box(r, x + 28 - w, y + 28 + dy, 2 * w, 1, 34, 158, 217);
    }
    triangle(r, x + 10, y + 27, x + 44, y + 14, x + 37, y + 43, 255, 255, 255);
    triangle(r, x + 21, y + 32, x + 39, y + 19, x + 25, y + 43, 205, 230, 245);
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
    int mem = pool("xkps", 256 * 1024, 0);
    int ctx = sslInit(1024 * 1024);
    int lib = init(mem, ctx, 1024 * 1024);
    if (mem < 0 || ctx < 0 || lib < 0) return false;
    hTemplate = tmpl(lib, "XKPS", 2, 1);
    // ردود بعض المواقع (مثل GitHub) أكبر من الحد الافتراضي 0x80431073
    int (*headerMax)(int, size_t);
    if (hTemplate >= 0 && symbol(http, "sceHttpSetResponseHeaderMaxSize", headerMax))
        headerMax(hTemplate, 64 * 1024);
    return hTemplate >= 0;
}

// method: 0 = GET, 2 = HEAD
static std::string request(const std::string& url, int method, long long* size,
                           unsigned char* out, size_t want,
                           unsigned long long from = 0) {
    if (!url.empty() && url[0] == '/') {
        FILE* f = fopen(url.c_str(), "rb");
        if (!f) return "cannot open file";
        bool ok = true;
        if (size) { ok = fseeko(f, 0, SEEK_END) == 0; *size = ftello(f); }
        if (ok && out) ok = fseeko(f, from, SEEK_SET) == 0 && fread(out, 1, want, f) == want;
        fclose(f);
        return ok ? "OK" : "short read";
    }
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
    bool local = !url.empty() && url[0] == '/';
    if (!local && url.compare(0, 7, "http://") != 0 && url.compare(0, 8, "https://") != 0) return "bad link";
    for (unsigned char ch : url) if (ch <= 32) return "bad link (spaces)";
    // بعض المواقع ترفض HEAD: نكمل ونفحص ترويسة PKG مباشرة
    if (request(url, 2, &size, nullptr, 0) != "OK") size = 0;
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

// مكتبات النظام الداخلية تتحمل عن طريق sceSysmodule ثم نبحث عن رقمها
static int loadInternal(uint32_t id, const char* name) {
    int (*load)(uint32_t) = nullptr;
    int (*list)(int*, size_t, size_t*) = nullptr;
    int (*info)(int, void*) = nullptr;
    int sys = loadModule("libSceSysmodule.sprx");
    if (!symbol(sys, "sceSysmoduleLoadModuleInternal", load) ||
        !symbol(0x2001, "sceKernelGetModuleList", list) ||
        !symbol(0x2001, "sceKernelGetModuleInfo", info))
        return loadModule((std::string(name) + ".sprx").c_str());
    int ret = load(id);
    if (ret) {
        // إذا فشل sysmodule نجرب التحميل المباشر من مسار المكتبة
        int h = loadModule((std::string(name) + ".sprx").c_str());
        if (h > 0) return h;
        char m[128];
        snprintf(m, sizeof(m), "%s: sysmodule 0x%08X, path 0x%08X", name, (unsigned)ret, (unsigned)h);
        notify(m);
        return ret < 0 ? ret : -ret;
    }
    static int handles[256];
    size_t count = 0;
    if (list(handles, 256, &count) == 0)
        for (size_t i = 0; i < count && i < 256; i++) {
            alignas(8) unsigned char m[0x160] = {};
            size_t len = sizeof(m);
            memcpy(m, &len, sizeof(len));
            if (info(handles[i], m) == 0 && strstr((const char*)m + 8, name))
                return handles[i];
        }
    return loadModule((std::string(name) + ".sprx").c_str());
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

// فك الـ sandbox عن طريق GoldHEN (syscall 500، الأمر 2) - بدونه لا تتحمل AppInstUtil
struct JailbreakBackup {
    uint32_t uid, ruid, rgid, groups;
    uint64_t paid, caps[2];
    void* prison;
    void *cdir, *jdir, *rdir;
};
static bool jailbreak() {
    static JailbreakBackup backup;
    static bool done = false;
    if (done) return true;
    long ret = 500;              // رقم الـ syscall
    unsigned char failed = 0;
    register long cmd __asm__("rdi") = 2;
    register void* data __asm__("rsi") = &backup;
    __asm__ volatile("syscall; setc %1"
        : "+a"(ret), "=q"(failed), "+r"(cmd), "+r"(data)
        :: "rcx", "rdx", "r8", "r9", "r10", "r11", "cc", "memory");
    done = !failed && ret == 0;
    // بعد فك الـ sandbox لا تجد مكتبة SSL شهادات النظام (خطأ 0x8095F00C)
    // لذلك نوقف فحص شهادة الموقع. تنبيه: استخدم روابط تثق بها فقط
    if (done && hTemplate >= 0) {
        int (*disable)(int, uint32_t) = nullptr;
        int http = loadModule("libSceHttp.sprx");
        if (!symbol(http, "sceHttpsDisableOption", disable) || disable(hTemplate, 0x01) < 0)
            notify("SSL option failed");
    }
    return done;
}

// رقم المستخدم، ناخذه عند التشغيل قبل الـ jailbreak (في padOpen)
static std::atomic<int> gUserId{-1};
static std::atomic<int> gUserError{0};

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

    {
        std::lock_guard<std::mutex> lock(manifestLock);
        std::string n = std::to_string(size);
        std::string local = "http://" + localIp() + ":" + std::to_string(PORT) + "/" +
                            std::to_string(sources.size()) + ".pkg";
        sources.push_back({url, (unsigned long long)size});
        manifest = "{\"originalFileSize\":" + n + ",\"packageDigest\":\"" + digest +
                   "\",\"numberOfSplitFiles\":1,\"pieces\":[{\"url\":\"" + local +
                   "\",\"fileOffset\":0,\"fileSize\":" + n +
                   ",\"hashValue\":\"0000000000000000000000000000000000000000\"}]}";
    }

    if (!jailbreak()) return "install: GoldHEN jailbreak failed";
    int util = loadInternal(0x80000014, "libSceAppInstUtil");
    if (util <= 0) return hexError("load AppInstUtil", util);
    int bgft = loadInternal(0x8000002A, "libSceBgft");
    if (bgft <= 0) return hexError("load Bgft", bgft);

    int (*appInit)() = nullptr;
    int (*bgftInit)(OrbisBgftInitParams*) = nullptr;
    int (*reg)(OrbisBgftDownloadParam*, int*) = nullptr;
    int (*start)(int) = nullptr;
    if (!symbol(util, "sceAppInstUtilInitialize", appInit) ||
        (!symbol(bgft, "sceBgftServiceIntInit", bgftInit) && !symbol(bgft, "sceBgftServiceInit", bgftInit)) ||
        !symbol(bgft, "sceBgftServiceDownloadRegisterTask", reg) ||
        !symbol(bgft, "sceBgftServiceIntDownloadStartTask", start))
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
        ready = true;
    }

    int user = gUserId;
    if (user < 0) return hexError("get user", gUserError);
    int ret = 0;

    static std::string link;
    link = "http://" + localIp() + ":" + std::to_string(PORT) + "/m.json";
    OrbisBgftDownloadParam params;
    memset(&params, 0, sizeof(params));
    params.entitlementType = 5;
    params.userId = user;
    params.id = contentId;
    params.contentUrl = link.c_str();
    static std::string shownName;
    shownName = name.empty() ? std::string(title) : name;
    params.contentName = shownName.c_str();
    params.iconPath = "";
    params.playgoScenarioId = "0";
    params.option = ORBIS_BGFT_TASK_OPT_DISABLE_CDN_QUERY_PARAM;
    params.packageType = "PS4GD";
    params.packageSubType = "";
    params.packageSize = size;

    int task = -1;
    if (url[0] == '/') {
        // ملف مرفوع: يثبت من ذاكرة البلي مباشرة بدون أي تنزيل
        int (*regLocal)(OrbisBgftDownloadParamEx*, int*) = nullptr;
        if (!symbol(bgft, "sceBgftServiceIntDownloadRegisterTaskByStorageEx", regLocal))
            return "install: no storage install function";
        static std::string path;
        path = "/user" + url;                 // /data/... -> /user/data/...
        OrbisBgftDownloadParamEx ex;
        memset(&ex, 0, sizeof(ex));
        ex.params.entitlementType = 5;
        ex.params.userId = user;
        ex.params.id = contentId;
        ex.params.contentUrl = path.c_str();
        ex.params.contentName = shownName.c_str();
        ex.params.iconPath = "";
        ex.params.playgoScenarioId = "0";
        ex.params.option = ORBIS_BGFT_TASK_OPT_FORCE_UPDATE;
        ex.slot = 0;
        ret = regLocal(&ex, &task);
    } else
    ret = reg(&params, &task);
    // ملفات fPKG ممكن يرفضها التسجيل العادي (0x80990004) فنجرب تسجيل الـ debug
    if (url[0] != '/' && (unsigned)ret == 0x80990004u) {
        int (*regDebug)(OrbisBgftDownloadParam*, int*) = nullptr;
        if (symbol(bgft, "sceBgftServiceIntDebugDownloadRegisterPkg", regDebug) ||
            symbol(bgft, "sceBgftServiceDebugDownloadRegisterPkg", regDebug)) {
            task = -1;
            ret = regDebug(&params, &task);
            if (ret && (unsigned)ret != 0x80990088u) return hexError("debug register", ret);
        }
    }
    if ((unsigned)ret == 0x80990088u) return "install: already installed";
    if (ret) return hexError("register", ret);
    ret = start(task);
    if (ret) return hexError("start", ret);
    if (!symbol(bgft, "sceBgftServiceDownloadGetProgress", gProgress))
        symbol(bgft, "sceBgftServiceIntDownloadGetProgress", gProgress);
    auto pick = [bgft](const char* a, const char* b, int (*&fn)(int)) {
        if (!symbol(bgft, a, fn)) symbol(bgft, b, fn);
    };
    pick("sceBgftServiceDownloadPauseTask", "sceBgftServiceIntDownloadPauseTask", gPause);
    pick("sceBgftServiceDownloadResumeTask", "sceBgftServiceIntDownloadResumeTask", gResume);
    pick("sceBgftServiceDownloadStopTask", "sceBgftServiceIntDownloadStopTask", gStop);
    pick("sceBgftServiceDownloadUnregisterTask", "sceBgftServiceIntDownloadUnregisterTask", gRemove);
    gTask = task;
    return "install started - check Notifications";
}

// أزرار يد التحكم
static int (*padRead)(int, void*) = nullptr;
static int padHandle = -1;

static void padOpen() {
    int pad = loadModule("libScePad.sprx"), users = loadModule("libSceUserService.sprx");
    int (*init)();
    int (*open)(int, int, int, void*);
    int (*userInit)(void*);
    int (*getUser)(int*);
    if (!symbol(pad, "scePadInit", init) || !symbol(pad, "scePadOpen", open) ||
        !symbol(pad, "scePadReadState", padRead) ||
        !symbol(users, "sceUserServiceInitialize", userInit) ||
        !symbol(users, "sceUserServiceGetInitialUser", getUser)) return;
    int started = userInit(nullptr);
    int user = 0;
    init();
    int got = getUser(&user);
    if (got == 0) {
        gUserId = user;
        padHandle = open(user, 0, 0, nullptr);
    } else gUserError = started ? started : got;
}

static unsigned int padButtons() {
    alignas(8) static unsigned char data[512];
    if (padHandle < 0 || !padRead || padRead(padHandle, data) != 0) return 0;
    unsigned int b;
    memcpy(&b, data, 4);
    return b;
}

static void checker() {
    size_t done = 0;
    for (;;) {
        std::string url;
        {
            std::lock_guard<std::mutex> lock(queueLock);
            if (done < queue.size()) url = queue[done];
        }
        if (url.empty()) { usleep(200000); continue; }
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
        done++;
    }
}

static bool sendAll(int c, const void* data, size_t n) {
    const char* p = (const char*)data;
    while (n > 0) {
        int sent = send(c, p, n, 0);
        if (sent <= 0) return false;
        p += sent;
        n -= sent;
    }
    return true;
}

// إشعارات تشخيص: أول 12 فقط حتى لا تمتلئ الشاشة
static void trace(const char* what, unsigned long long a, unsigned long long b) {
    static std::atomic<int> count(0);
    if (count++ >= 12) return;
    char m[160];
    snprintf(m, sizeof(m), "%s %llu %llu", what, a, b);
    notify(m);
}

// ينقل الجزء المطلوب من الموقع إلى نظام PS4، ويعيد الاتصال إذا انقطع
static void stream(int c, const std::string& url, unsigned long long from,
                   unsigned long long to) {
    std::vector<unsigned char> buf(64 * 1024);
    if (!url.empty() && url[0] == '/') {
        FILE* f = fopen(url.c_str(), "rb");
        if (!f) return;
        if (fseeko(f, from, SEEK_SET) == 0)
            while (from <= to) {
                unsigned long long left = to - from + 1;
                size_t n = fread(buf.data(), 1, left < buf.size() ? (size_t)left : buf.size(), f);
                if (n == 0 || !sendAll(c, buf.data(), n)) break;
                from += n;
            }
        fclose(f);
        return;
    }
    int failures = 0;
    while (from <= to && failures < 5) {
        unsigned long long before = from;
        int conn = hConn(hTemplate, url.c_str(), 0);
        int q = conn >= 0 ? hReq(conn, 0, url.c_str(), 0) : -1;
        bool clientGone = false;
        if (q >= 0) {
            std::string range = "bytes=" + std::to_string(from) + "-" + std::to_string(to);
            hHeader(q, "Range", range.c_str(), 0);
            int code = 0, ret = hSend(q, nullptr, 0);
            if (ret >= 0) hStatus(q, &code);
            if (code != 206 && !(code == 200 && from == 0))
                trace("E2 remote send/code", (unsigned)ret, code);
            else {
                while (from <= to) {
                    unsigned long long left = to - from + 1;
                    size_t want = left < buf.size() ? (size_t)left : buf.size();
                    int n = hRead(q, buf.data(), want);
                    if (n <= 0) { trace("E3 remote read/at", (unsigned)n, from); break; }
                    if (!sendAll(c, buf.data(), n)) {
                        trace("E4 PS4 closed at", from, to);
                        clientGone = true;
                        break;
                    }
                    from += n;
                }
            }
            hDelReq(q);
        } else trace("E1 remote open", (unsigned)conn, (unsigned)q);
        if (conn >= 0) hDelConn(conn);
        if (clientGone) return;
        if (from > before) failures = 0;
        else { failures++; sleep(2); }
    }
}

static void servePkg(int c, const std::string& req, bool head) {
    size_t id = strtoul(req.c_str() + req.find('/') + 1, nullptr, 10);
    Source src = {"", 0};
    {
        std::lock_guard<std::mutex> lock(manifestLock);
        if (id < sources.size()) src = sources[id];
    }
    unsigned long long from = 0, to = src.size - 1;
    bool partial = false;
    std::string low = req;
    for (char& ch : low) if (ch >= 'A' && ch <= 'Z') ch += 32;
    size_t at = low.find("\r\nrange: bytes=");
    if (at != std::string::npos) {
        char* end = nullptr;
        from = strtoull(req.c_str() + at + 15, &end, 10);
        if (*end == '-' && end[1] >= '0' && end[1] <= '9') to = strtoull(end + 1, nullptr, 10);
        partial = true;
    }
    if (to >= src.size) to = src.size - 1;
    if (src.url.empty() || from > to) {
        const char* no = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        sendAll(c, no, strlen(no));
        return;
    }
    trace(head ? "P0 PS4 HEAD" : "P1 PS4 GET", from, to);
    std::string h = partial ? "HTTP/1.1 206 Partial Content\r\n" : "HTTP/1.1 200 OK\r\n";
    h += "Content-Type: application/octet-stream\r\nAccept-Ranges: bytes\r\nContent-Length: " +
         std::to_string(to - from + 1) + "\r\n";
    if (partial)
        h += "Content-Range: bytes " + std::to_string(from) + "-" + std::to_string(to) + "/" +
             std::to_string(src.size) + "\r\n";
    h += "Connection: close\r\n\r\n";
    if (sendAll(c, h.data(), h.size()) && !head) stream(c, src.url, from, to);
}

// يستقبل الملف من المتصفح ويحفظه على البلي ثم يضيفه للقائمة
static void upload(int c, const std::string& req) {
    static std::atomic<bool> busy(false);
    static int number = 0;
    auto reply = [c](const char* msg) {
        std::string out = "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nConnection: close\r\nContent-Length: " +
                          std::to_string(strlen(msg)) + "\r\n\r\n" + msg;
        sendAll(c, out.data(), out.size());
    };
    std::string low = req.substr(0, req.find("\r\n\r\n"));
    for (char& ch : low) if (ch >= 'A' && ch <= 'Z') ch += 32;
    size_t at = low.find("\r\ncontent-length:");
    unsigned long long total = at == std::string::npos ? 0 : strtoull(low.c_str() + at + 17, nullptr, 10);
    if (total < 4096) { reply("ملف غير صالح"); return; }
    if (busy.exchange(true)) { reply("يوجد رفع آخر الآن"); return; }
    if (!jailbreak()) { busy = false; reply("فشل GoldHEN"); return; }
    if (number == 0)   // حذف ملفات التشغيل السابق لتوفير المساحة
        for (int i = 0; i < 100; i++) remove(("/data/xkps_" + std::to_string(i) + ".pkg").c_str());
    std::string path = "/data/xkps_" + std::to_string(number++) + ".pkg";
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { busy = false; reply("لا يمكن إنشاء الملف"); return; }
    timeval tv = {60, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    size_t body = req.find("\r\n\r\n") + 4;
    unsigned long long got = req.size() - body;
    bool ok = got == 0 || fwrite(req.data() + body, 1, got, f) == got;
    std::vector<char> buf(256 * 1024);
    int last = -1;
    while (ok && got < total) {
        int n = recv(c, buf.data(), buf.size(), 0);
        if (n <= 0) break;
        ok = fwrite(buf.data(), 1, n, f) == (size_t)n;
        got += n;
        int pct = (int)(got * 100 / total);
        if (pct != last && gState != 2) { last = pct; setName("UPLOAD " + std::to_string(pct) + "%"); }
    }
    if (fclose(f) != 0) ok = false;
    if (ok && got == total) {
        { std::lock_guard<std::mutex> lock(queueLock); queue.push_back(path); }
        reply("تم الرفع، التثبيت يبدأ الآن على البلي");
    } else {
        remove(path.c_str());
        setName("UPLOAD FAILED");
        reply(ok ? "انقطع الرفع" : "لا توجد مساحة كافية");
    }
    busy = false;
}

// ===== الخلفية والأغنية =====
static const int BG_FRAMES = 126, BG_FPS = 12;
// تُقرأ كلها للذاكرة عند التشغيل، لأن مسار /app0 يتغير بعد فك الـ sandbox
static std::vector<unsigned char> gFrames[BG_FRAMES], gWebVideo, gWebMusic;
static std::vector<unsigned char> readAll(const std::string& path) {
    std::vector<unsigned char> d;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return d;
    unsigned char b[65536];
    size_t n;
    while ((n = fread(b, 1, sizeof(b), f)) > 0) d.insert(d.end(), b, b + n);
    fclose(f);
    return d;
}

static std::mutex bgLock;
static SDL_Surface* bgNext = nullptr;
// فك صور JPG في thread مستقل حتى لا تتأخر الواجهة
static void bgDecoder() {
    Uint32 start = SDL_GetTicks();
    int last = -1;
    for (;;) {
        int i = (int)((unsigned long long)(SDL_GetTicks() - start) * BG_FPS / 1000 % BG_FRAMES);
        if (i == last || gFrames[i].empty()) { SDL_Delay(5); continue; }
        last = i;
        SDL_Surface* raw = IMG_Load_RW(SDL_RWFromConstMem(gFrames[i].data(), gFrames[i].size()), 1);
        if (!raw) { notify(IMG_GetError()); return; }
        SDL_Surface* s = SDL_ConvertSurfaceFormat(raw, SDL_PIXELFORMAT_ARGB8888, 0);
        SDL_FreeSurface(raw);
        std::lock_guard<std::mutex> lock(bgLock);
        if (bgNext) SDL_FreeSurface(bgNext);
        bgNext = s;
    }
}

// music.wav يجب أن يكون 48000Hz ستيريو 16-bit
static void music() {
    SDL_AudioSpec spec;
    Uint8* data = nullptr;
    Uint32 len = 0;
    if (!SDL_LoadWAV("/app0/assets/music.wav", &spec, &data, &len)) { notify("music.wav missing"); return; }
    if (spec.freq != 48000 || spec.channels != 2 || spec.format != AUDIO_S16LSB) { notify("music.wav wrong format"); return; }
    int mod = loadModule("libSceAudioOut.sprx");
    int (*init)();
    int (*open)(int, int, int, uint32_t, uint32_t, uint32_t);
    int (*output)(int, const void*);
    if (!symbol(mod, "sceAudioOutInit", init) || !symbol(mod, "sceAudioOutOpen", open) ||
        !symbol(mod, "sceAudioOutOutput", output)) return;
    init();
    int h = open(0xFF, 0, 0, 1024, 48000, 1);
    if (h < 0) { notify("audio open failed"); return; }
    static Uint8 block[4096];
    Uint32 pos = 0;
    for (;;) {
        for (Uint32 i = 0; i < sizeof(block); i++) { block[i] = data[pos]; pos = (pos + 1) % len; }
        output(h, block);
    }
}

// لوحة شفافة حتى تبقى الكتابة واضحة فوق الخلفية
static void panel(SDL_Renderer* r, int x, int y, int w, int h) {
    SDL_Rect rc = {x, y, w, h};
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(r, 0, 12, 6, 165);
    SDL_RenderFillRect(r, &rc);
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_NONE);
}

// يرسل الفيديو والأغنية للمتصفح (مع Range حتى يعمل على الآيفون)
static void sendMedia(int c, const std::string& req, const std::vector<unsigned char>& d, const char* type) {
    size_t from = 0, to = d.empty() ? 0 : d.size() - 1;
    size_t at = req.find("\r\nRange: bytes=");
    if (at == std::string::npos) at = req.find("\r\nrange: bytes=");
    if (at != std::string::npos) {
        char* end = nullptr;
        from = strtoull(req.c_str() + at + 15, &end, 10);
        if (*end == '-' && end[1] >= '0' && end[1] <= '9') to = strtoull(end + 1, nullptr, 10);
    }
    if (!d.empty() && to >= d.size()) to = d.size() - 1;
    if (d.empty() || from > to) {
        const char* no = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        sendAll(c, no, strlen(no));
        return;
    }
    std::string h = at != std::string::npos ? "HTTP/1.1 206 Partial Content\r\nContent-Range: bytes " +
        std::to_string(from) + "-" + std::to_string(to) + "/" + std::to_string(d.size()) + "\r\n" : "HTTP/1.1 200 OK\r\n";
    h += std::string("Content-Type: ") + type + "\r\nAccept-Ranges: bytes\r\nContent-Length: " +
         std::to_string(to - from + 1) + "\r\nConnection: close\r\n\r\n";
    if (sendAll(c, h.data(), h.size())) sendAll(c, d.data() + from, to - from + 1);
}

static void handle(int c) {
    timeval tv = {1, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    std::string req;
    char buf[1024];
    while (req.size() < 8192 && req.find("\r\n\r\n") == std::string::npos) {
        int n = recv(c, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, n);
    }
    if (req.compare(0, 12, "POST /upload") == 0 && req.find("\r\n\r\n") != std::string::npos) {
        upload(c, req);
        close(c);
        return;
    }
    // طلبات ملف اللعبة: "/0.pkg" ، "/1.pkg" ...
    size_t slash = req.find('/'), space = req.find(' ', slash);
    if (slash != std::string::npos && space != std::string::npos && space - slash > 4 &&
        req.compare(space - 4, 4, ".pkg") == 0 && req[slash + 1] >= '0' && req[slash + 1] <= '9') {
        servePkg(c, req, req.compare(0, 5, "HEAD ") == 0);
        close(c);
        return;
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
    if (req.compare(0, 11, "GET /bg.mp4") == 0) { sendMedia(c, req, gWebVideo, "video/mp4"); close(c); return; }
    if (req.compare(0, 14, "GET /music.m4a") == 0) { sendMedia(c, req, gWebMusic, "audio/mp4"); close(c); return; }
    std::string page =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\n\r\n"
        R"HTML(<!doctype html><html lang=ar dir=rtl><meta name=viewport content="width=device-width,initial-scale=1">
<title>XKPS</title><style>
*{box-sizing:border-box}body{margin:0;min-height:100vh;display:flex;flex-direction:column;justify-content:space-between;padding:20px;background:#06140c;color:#fff;font-family:sans-serif}
video{position:fixed;inset:0;width:100%;height:100%;object-fit:cover;z-index:-1}
h1{margin:0;font-size:44px;color:#4dff7c;text-shadow:0 2px 12px #000}
header{display:flex;justify-content:space-between;align-items:center}
main{background:rgba(3,18,9,.72);border:1px solid #4dff7c55;border-radius:22px;padding:20px;max-width:520px;width:100%;margin:auto auto 0}
button,label{display:block;width:100%;padding:16px;border-radius:14px;font:inherit;text-align:center;border:1px solid #4dff7c;background:none;color:#fff;margin-top:12px;overflow-wrap:anywhere}
#go{background:#4dff7c;color:#04210f;font-weight:bold}
header button{width:auto;margin:0;padding:10px 16px;background:#0008}
input{position:absolute;opacity:0;width:1px}progress{width:100%;margin-top:14px;accent-color:#4dff7c}
</style><video src=/bg.mp4 autoplay muted loop playsinline></video><audio id=a src=/music.m4a loop></audio>
<header><h1>XKPS</h1><button id=m>تشغيل الأغنية</button></header>
<main><h2 style=margin:0>رفع ملف مباشر</h2><label><input id=f type=file accept=.pkg><span id=n>اختيار ملف PKG</span></label>
<button id=go>رفع وتثبيت</button><progress id=p max=100 value=0 hidden></progress><p id=s role=status></p></main><script>
m.onclick=function(){if(a.paused){a.play();m.textContent='إيقاف الأغنية'}else{a.pause();m.textContent='تشغيل الأغنية'}};
f.onchange=function(){if(f.files[0])n.textContent=f.files[0].name};
go.onclick=function(){var file=f.files[0];if(!file){s.textContent='اختر ملف أولاً';return}
go.disabled=true;p.hidden=false;var x=new XMLHttpRequest();x.open('POST','/upload');
x.upload.onprogress=function(e){p.value=e.loaded*100/e.total;s.textContent=Math.floor(p.value)+'%'};
x.onload=function(){s.textContent=x.responseText;go.disabled=false};
x.onerror=function(){s.textContent='انقطع الاتصال، حاول مرة ثانية';go.disabled=false};
x.send(file)};
</script>)HTML";
    sendAll(c, page.data(), page.size());
    close(c);
}

// كل اتصال في thread مستقل حتى لا يوقف التحميل باقي الطلبات
static void serve(int server) {
    int c = accept(server, nullptr, nullptr);
    if (c < 0) { usleep(100000); return; }
    std::thread(handle, c).detach();
}

int main(int, char**) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    signal(SIGPIPE, SIG_IGN);
    notify("1 start v10");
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
    IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG);
    for (int i = 0; i < BG_FRAMES; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/app0/assets/bg/%03d.jpg", i);
        gFrames[i] = readAll(p);
    }
    gWebVideo = readAll("/app0/assets/bg.mp4");
    gWebMusic = readAll("/app0/assets/music.m4a");
    std::thread(bgDecoder).detach();
    std::thread(music).detach();
    SDL_Texture* bg = SDL_CreateTexture(r, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, 1920, 1080);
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

    padOpen();
    Uint32 frame = 0, lastPoll = 0, lastMove = 0;
    unsigned int oldButtons = 0;
    bool paused = false;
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
        {
            std::lock_guard<std::mutex> lock(bgLock);
            if (bgNext) {
                SDL_UpdateTexture(bg, nullptr, bgNext->pixels, bgNext->pitch);
                SDL_FreeSurface(bgNext);
                bgNext = nullptr;
            }
        }
        SDL_RenderCopy(r, bg, nullptr, nullptr);
        panel(r, 100, 430, 860, 580);
        panel(r, 1180, 210, 640, 760);
        if (logo) {
            SDL_Rect d = {360, 40, 420, 420};
            SDL_RenderCopy(r, logo, nullptr, &d);
        }
        int task = gTask, state = gState;
        if (task != shownTask) { shownTask = task; done = total = 0; speed = 0; shown = 0; paused = false; lastPoll = lastMove = now; }
        unsigned int buttons = padButtons(), pressed = buttons & ~oldButtons;
        oldButtons = buttons;
        if (state == 2 && task >= 0) {
            if (pressed & 0x8000) {            // مربع: إيقاف مؤقت / متابعة
                int (*fn)(int) = paused ? gResume : gPause;
                if (fn && fn(task) == 0) { paused = !paused; speed = 0; lastMove = now; }
                else notify("pause not available");
            } else if (pressed & 0x2000) {     // دائرة: إلغاء
                int stopped = gStop ? gStop(task) : -1;
                int removed = gRemove ? gRemove(task) : -1;
                if (stopped == 0 || removed == 0) {
                    gTask = -1; gState = 0; setName("");
                    setIcon(std::vector<unsigned char>());
                    task = -1; state = 0;
                    notify("cancelled");
                } else notify("cancel failed - use Notifications");
            }
        }
        if (gIconVer != iconVer) {
            std::lock_guard<std::mutex> lock(nameLock);
            iconVer = gIconVer;
            if (icon) { SDL_DestroyTexture(icon); icon = nullptr; }
            if (!gIcon.empty()) icon = pngTexture(r, gIcon, 340);
        }
        if (state == 2 && task >= 0 && gProgress && now - lastPoll >= 1000) {
            BgftProgress p;
            memset(&p, 0, sizeof(p));
            if (gProgress(task, &p) == 0) {
                unsigned long cur = p.lengthTotal ? p.transferredTotal : p.transferred;
                if (cur > done) lastMove = now;
                if (cur >= done)
                    speed = (cur - done) / 1048576.0 * 1000 / (now - lastPoll);
                done = cur;
                total = p.lengthTotal ? p.lengthTotal : p.length;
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
        {   // لوحة التحميل ظاهرة دائمًا
            std::string name;
            { std::lock_guard<std::mutex> lock(nameLock); name = gName; }
            static const char* labels[] = {"READY", "CHECKING", "DOWNLOADING", "DONE", "FAILED"};
            double pct = state == 3 ? 100 : total ? done * 100.0 / total : 0;
            if (pct > 100) pct = 100;
            shown += (pct - shown) * 0.05;   // العداد يصعد بنعومة
            if (pct - shown < 0.5) shown = pct;
            text(r, 140, 480, 5, name.substr(0, 60));
            // أيقونة وتحتها شريط رفيع مثل PS4
            SDL_Rect ir = {140, 540, 340, 340};
            box(r, ir.x, ir.y, ir.w, ir.h, 25, 40, 70);
            if (icon) SDL_RenderCopy(r, icon, nullptr, &ir);
            box(r, 140, 900, 340, 26, 255, 255, 255);
            box(r, 143, 903, 334, 20, 20, 30, 60);
            int fill = (int)(328 * shown / 100);
            box(r, 146, 906, fill, 14, 0, 220, 90);
            if (state == 1 || state == 2)   // لمعة متحركة
                box(r, 146 + (frame * 5) % 300, 906, 28, 14, 180, 255, 200);
            text(r, 530, 560, 5, state == 2 && paused ? "PAUSED" : labels[state]);
            if (state == 2) {
                text(r, 140, 970, 3, "SQUARE: PAUSE / RESUME     CIRCLE: CANCEL");
                if (!paused && now - lastMove > 15000)
                    text(r, 530, 890, 3, "NO DATA " + std::to_string((now - lastMove) / 1000) + " S");
            }
            text(r, 530, 630, 16, std::to_string((int)shown) + "%");
            if (state == 0 || state == 2) {
                char line[64];
                snprintf(line, sizeof(line), "%.1f MB/S", speed);
                text(r, 530, 780, 5, line);
                snprintf(line, sizeof(line), "%lu / %lu MB", done / 1048576, total / 1048576);
                text(r, 530, 840, 4, line);
            }
        }
        // قناة تلجرام تحت الباركود
        const int ty = qy + size + 4 * s + 36;
        telegramLogo(r, 1258, ty);
        text(r, 1334, ty + 14, 4, "@PlayStationps4as");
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
