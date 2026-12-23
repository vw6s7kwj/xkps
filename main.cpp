#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include <orbis/libkernel.h>
#include <orbis/SystemService.h>
#include <cstring>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <cstdio>
#include <thread>
#include <mutex>
#include <string>
#include <vector>
#include "qrcodegen.hpp"

static const int PORT = 12800;
static std::vector<std::string> queue;
static std::mutex queueLock;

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

static void serve(int server) {
    int c = accept(server, nullptr, nullptr);
    if (c < 0) { usleep(100000); return; }
    timeval tv = {1, 0};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    std::string req;
    char buf[1024];
    while (req.size() < 8192 && req.find("\r\n") == std::string::npos) {
        int n = recv(c, buf, sizeof(buf), 0);
        if (n <= 0) break;
        req.append(buf, n);
    }
    std::string msg;
    if (req.compare(0, 7, "GET /?u") == 0) {
        size_t a = req.find('='), b = req.find(' ', 4);
        if (a != std::string::npos && b != std::string::npos && b > a) {
            std::string url = decode(req.substr(a + 1, b - a - 1));
            std::lock_guard<std::mutex> lock(queueLock);
            if (url.compare(0, 4, "http") == 0 && queue.size() < 8) {
                queue.push_back(url);
                msg = "<p>تمت إضافة الرابط إلى القائمة</p>";
            } else msg = "<p>رابط غير صالح أو القائمة ممتلئة</p>";
        }
    }
    std::string page =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nConnection: close\r\n\r\n"
        "<!doctype html><html dir=rtl><meta name=viewport content='width=device-width'>"
        "<body style='background:#000;color:#3f6;font-family:sans-serif;padding:24px'>"
        "<h1>XKPS</h1><form><input name=u type=url required placeholder='ضع هنا رابط PKG' "
        "style='width:100%;padding:14px' dir=ltr><button style='width:100%;padding:14px;margin-top:12px'>"
        "إرسال</button></form>" + msg;
    send(c, page.data(), page.size(), 0);
    close(c);
}

int main(int, char**) {
    setvbuf(stdout, nullptr, _IONBF, 0);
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
    SDL_Surface* img = IMG_Load("/app0/assets/images/logo.png");
    SDL_Texture* logo = img ? SDL_CreateTextureFromSurface(r, img) : nullptr;
    if (img) SDL_FreeSurface(img);

    notify("3 logo done");

    int server = startServer();
    std::string ip = localIp();
    bool online = server >= 0 && !ip.empty();
    // accept() blocks, so the server runs on its own thread
    if (server >= 0) std::thread([server] { for (;;) serve(server); }).detach();
    notify(online ? "4 network ok" : "4 network failed");
    using qrcodegen::QrCode;
    const std::string link = "http://" + ip + ":" + std::to_string(PORT) + "/";
    const QrCode qr = QrCode::encodeText(link.c_str(), QrCode::Ecc::MEDIUM);
    const int s = 600 / (qr.getSize() + 8), size = qr.getSize() * s;
    const int qx = 1500 - size / 2, qy = 540 - size / 2;

    while (true) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {}
        size_t count;
        { std::lock_guard<std::mutex> lock(queueLock); count = queue.size(); }
        Uint32 t = SDL_GetTicks();
        box(r, 0, 0, 1920, 1080, 0, 0, 0);
        for (int i = 0; i < 90; i++) {
            int w = 3 + i % 5;
            int x = (i * 397) % 1920;
            int y = 1080 - int((t / (12 + i % 9) + i * 211) % 1090);
            box(r, x, y, w, w, 0, 60 + (i * 37) % 160, 20);
        }
        if (logo) {
            SDL_Rect d = {360, 40, 420, 420};
            SDL_RenderCopy(r, logo, nullptr, &d);
        }
        for (int i = 0; i < 8; i++) {
            bool used = i < (int)count;
            box(r, 140, 500 + i * 65, 860, 48, used ? 0 : 20, used ? 150 : 30, used ? 40 : 22);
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
