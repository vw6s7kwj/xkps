#include <SDL2/SDL.h>
#include "qrcodegen.hpp"

static void box(SDL_Renderer* r, int x, int y, int w, int h, int R, int G, int B) {
    SDL_Rect rc = {x, y, w, h};
    SDL_SetRenderDrawColor(r, R, G, B, 255);
    SDL_RenderFillRect(r, &rc);
}

int main(int, char**) {
    if (SDL_Init(SDL_INIT_VIDEO) != 0) return 1;
    SDL_Window* win = SDL_CreateWindow("XKPS", SDL_WINDOWPOS_CENTERED,
                                       SDL_WINDOWPOS_CENTERED, 1920, 1080, 0);
    if (!win) return 1;
    SDL_Renderer* r = SDL_CreateSoftwareRenderer(SDL_GetWindowSurface(win));
    if (!r) return 1;

    using qrcodegen::QrCode;
    const QrCode qr = QrCode::encodeText("https://github.com/vw6s7kwj/xkps",
                                         QrCode::Ecc::MEDIUM);
    const int s = 18, size = qr.getSize() * s;
    const int x0 = (1920 - size) / 2, y0 = (1080 - size) / 2;

    while (true) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {}
        box(r, 0, 0, 1920, 1080, 10, 20, 12);
        box(r, 0, 1040, 1920, 40, 0, 130, 30);
        box(r, x0 - 4 * s, y0 - 4 * s, size + 8 * s, size + 8 * s, 255, 255, 255);
        for (int y = 0; y < qr.getSize(); y++)
            for (int x = 0; x < qr.getSize(); x++)
                if (qr.getModule(x, y)) box(r, x0 + x * s, y0 + y * s, s, s, 0, 0, 0);
        SDL_RenderPresent(r);
        SDL_UpdateWindowSurface(win);
        SDL_Delay(16);
    }
}
