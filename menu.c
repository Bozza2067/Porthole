// A small menu bar drawn inside the SDL renderer.
#include "menu.h"
#include <SDL3_ttf/SDL_ttf.h>
#include <fontconfig/fontconfig.h>

#define ROW_H 30
#define SEP_H 9
#define SLIDER_H 34
#define DROP_W 300
#define PAD 12
#define SLIDER_MAX 1.5f

typedef enum { K_CHECK, K_RADIO, K_ACTION, K_SLIDER, K_SEP } Kind;
typedef struct { Kind kind; MenuId id; const char *label, *key; } Item;
typedef struct { const char *title; Item items[7]; int n; } Menu;

static const Menu MENUS[] = {
    {"View", {{K_CHECK, M_FULLSCREEN, "Fullscreen", "F / F11"},
              {K_CHECK, M_START_FULLSCREEN, "Start in fullscreen", NULL},
              {K_CHECK, M_BAR, "Show menu bar", "Alt"},
              {K_CHECK, M_STATS, "Show statistics", "I"},
              {K_SEP, M_NONE, NULL, NULL},
              {K_ACTION, M_QUIT, "Quit", "Ctrl+Q"}}, 6},
    {"Video", {{K_RADIO, M_720P60, "720p, 60 fps (smoother)", "Tab"},
               {K_RADIO, M_1080P30, "1080p, 30 fps (sharper)", "Tab"}}, 2},
    {"Audio", {{K_CHECK, M_MUTE, "Mute", "M"},
               {K_SEP, M_NONE, NULL, NULL},
               {K_SLIDER, M_VOLUME, "Volume", "Up / Down"}}, 3},
};
#define NMENUS ((int)SDL_arraysize(MENUS))

static TTF_TextEngine *engine;
static TTF_Font *font;
static int open_menu = -1;   // which dropdown is open
static int hot_title = -1, hot_item = -1;
static MenuId dragging = M_NONE;
static float title_x[NMENUS + 1];

static float text_w(const char *s) {
    int w = 0;
    if (font && TTF_GetStringSize(font, s, 0, &w, NULL)) return w;
    return SDL_strlen(s) * 8.f;
}

static void text_c(SDL_Renderer *r, float x, float y, float h, const char *s, Uint8 c) {
    if (font) {
        TTF_Text *t = TTF_CreateText(engine, font, s, 0);
        if (t) {
            int th = 0;
            TTF_GetTextSize(t, NULL, &th);
            TTF_SetTextColor(t, c, c, c, 255);
            TTF_DrawRendererText(t, x, SDL_roundf(y + (h - th) / 2));
            TTF_DestroyText(t);
            return;
        }
    }
    SDL_SetRenderDrawColor(r, c, c, c, 255);
    SDL_RenderDebugText(r, x, y + (h - 8) / 2, s);
}
static void text(SDL_Renderer *r, float x, float y, float h, const char *s) {
    text_c(r, x, y, h, s, 240);
}

static TTF_Font *open_system_font(void) {
    TTF_Font *f = NULL;
    FcPattern *p = FcNameParse((const FcChar8 *)"sans");
    FcResult res;
    FcConfigSubstitute(NULL, p, FcMatchPattern);
    FcDefaultSubstitute(p);
    FcPattern *m = FcFontMatch(NULL, p, &res);
    FcChar8 *file;
    if (m && FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch)
        f = TTF_OpenFont((const char *)file, 15);
    if (m) FcPatternDestroy(m);
    FcPatternDestroy(p);
    return f;
}

void menu_init(SDL_Renderer *r) {
    if (TTF_Init() && (engine = TTF_CreateRendererTextEngine(r))) font = open_system_font();
    if (!font) SDL_Log("Menu font unavailable, using built-in font: %s", SDL_GetError());
    float x = 4;
    for (int i = 0; i < NMENUS; i++) {
        title_x[i] = x;
        x += text_w(MENUS[i].title) + 2 * PAD;
    }
    title_x[NMENUS] = x;
}

void menu_shutdown(void) {
    if (font) TTF_CloseFont(font);
    if (engine) TTF_DestroyRendererTextEngine(engine);
    font = NULL;
    engine = NULL;
    TTF_Quit();
}

bool menu_is_open(void) { return open_menu >= 0; }

void menu_close(void) {
    if (dragging) menu_slider_set(dragging, menu_slider_get(dragging), true);
    dragging = M_NONE;
    open_menu = hot_title = hot_item = -1;
}

static float item_h(const Item *it) {
    return it->kind == K_SEP ? SEP_H : it->kind == K_SLIDER ? SLIDER_H : ROW_H;
}

static SDL_FRect item_rect(int m, int i, int width) {
    SDL_FRect f = {title_x[m], MENU_BAR_H + 4, DROP_W, 0};
    if (f.x + DROP_W > width) f.x = SDL_max(0, width - DROP_W);
    for (int k = 0; k < i; k++) f.y += item_h(&MENUS[m].items[k]);
    f.h = item_h(&MENUS[m].items[i]);
    return f;
}

static SDL_FRect drop_rect(int m, int width) {
    SDL_FRect a = item_rect(m, 0, width), b = item_rect(m, MENUS[m].n - 1, width);
    return (SDL_FRect){a.x, MENU_BAR_H, DROP_W, b.y + b.h + 4 - MENU_BAR_H};
}

// Slider track, between the label and the percentage.
static SDL_FRect track_rect(SDL_FRect row) {
    return (SDL_FRect){row.x + 92, row.y + row.h / 2 - 2, row.w - 92 - 58, 4};
}

static bool inside(const SDL_FRect *r, float x, float y) {
    return x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h;
}

static int title_at(float x, float y) {
    if (y < 0 || y >= MENU_BAR_H) return -1;
    for (int i = 0; i < NMENUS; i++)
        if (x >= title_x[i] && x < title_x[i + 1]) return i;
    return -1;
}

static int item_at(float x, float y, int width) {
    if (open_menu < 0) return -1;
    for (int i = 0; i < MENUS[open_menu].n; i++) {
        SDL_FRect r = item_rect(open_menu, i, width);
        if (MENUS[open_menu].items[i].kind != K_SEP && inside(&r, x, y)) return i;
    }
    return -1;
}

static void drag_to(float x, int width, bool done) {
    for (int i = 0; open_menu >= 0 && i < MENUS[open_menu].n; i++)
        if (MENUS[open_menu].items[i].id == dragging) {
            SDL_FRect t = track_rect(item_rect(open_menu, i, width));
            float v = SDL_clamp((x - t.x) / t.w, 0.f, 1.f) * SLIDER_MAX;
            menu_slider_set(dragging, SDL_roundf(v * 100) / 100, done);
        }
}

bool menu_event(const SDL_Event *e, bool visible, int width) {
    switch (e->type) {
    case SDL_EVENT_MOUSE_MOTION: {
        if (!visible) return false;
        float x = e->motion.x, y = e->motion.y;
        if (dragging) return drag_to(x, width, false), true;
        hot_title = title_at(x, y);
        if (open_menu >= 0 && hot_title >= 0) open_menu = hot_title;
        hot_item = item_at(x, y, width);
        return open_menu >= 0;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        if (!visible) return false;
        float x = e->button.x, y = e->button.y;
        int t = title_at(x, y);
        if (e->button.button != SDL_BUTTON_LEFT) return open_menu >= 0 || y < MENU_BAR_H;
        if (t >= 0) {
            if (open_menu == t) menu_close();
            else open_menu = t, hot_item = -1;
            hot_title = t;
            return true;
        }
        if (open_menu < 0) return y < MENU_BAR_H;
        SDL_FRect d = drop_rect(open_menu, width);
        if (!inside(&d, x, y)) return menu_close(), true;
        int i = item_at(x, y, width);
        if (i < 0) return true;
        const Item *it = &MENUS[open_menu].items[i];
        if (it->kind == K_SLIDER) {
            dragging = it->id;
            drag_to(x, width, false);
        } else {
            MenuId id = it->id;
            menu_close();
            menu_activate(id);
        }
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (e->button.button != SDL_BUTTON_LEFT || !dragging) return false;
        drag_to(e->button.x, width, true);
        dragging = M_NONE;
        return true;
    case SDL_EVENT_MOUSE_WHEEL: {
        int i = item_at(e->wheel.mouse_x, e->wheel.mouse_y, width);
        if (i < 0 || MENUS[open_menu].items[i].kind != K_SLIDER) return false;
        MenuId id = MENUS[open_menu].items[i].id;
        float v = menu_slider_get(id) + (e->wheel.y > 0 ? 0.05f : -0.05f);
        menu_slider_set(id, SDL_clamp(v, 0.f, SLIDER_MAX), true);
        return true;
    }
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        menu_close();
        return false;
    default:
        return false;
    }
}

static void fill(SDL_Renderer *r, SDL_FRect f, int cr, int cg, int cb, int a) {
    SDL_SetRenderDrawColor(r, cr, cg, cb, a);
    SDL_RenderFillRect(r, &f);
}

static void check_mark(SDL_Renderer *r, float x, float y) {
    SDL_SetRenderDrawColor(r, 120, 200, 90, 255);
    for (int k = 0; k < 2; k++) {
        SDL_RenderLine(r, x, y + 5 + k, x + 4, y + 9 + k);
        SDL_RenderLine(r, x + 4, y + 9 + k, x + 11, y + 1 + k);
    }
}

void menu_draw(SDL_Renderer *r, int width) {
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    fill(r, (SDL_FRect){0, 0, width, MENU_BAR_H}, 32, 34, 37, 255);
    for (int i = 0; i < NMENUS; i++) {
        SDL_FRect t = {title_x[i], 0, title_x[i + 1] - title_x[i], MENU_BAR_H};
        if (i == open_menu || i == hot_title) fill(r, t, 70, 74, 80, 255);
        text(r, t.x + PAD, 0, MENU_BAR_H, MENUS[i].title);
    }
    if (open_menu < 0) return;

    SDL_FRect d = drop_rect(open_menu, width);
    fill(r, d, 42, 45, 49, 250);
    SDL_SetRenderDrawColor(r, 85, 90, 97, 255);
    SDL_RenderRect(r, &d);
    for (int i = 0; i < MENUS[open_menu].n; i++) {
        const Item *it = &MENUS[open_menu].items[i];
        SDL_FRect row = item_rect(open_menu, i, width);
        if (it->kind == K_SEP) {
            fill(r, (SDL_FRect){row.x + 8, row.y + 4, row.w - 16, 1}, 85, 90, 97, 255);
            continue;
        }
        if (i == hot_item && it->kind != K_SLIDER)
            fill(r, (SDL_FRect){row.x + 2, row.y, row.w - 4, row.h}, 70, 74, 80, 255);
        if (it->kind == K_SLIDER) {
            char pct[16];
            float v = menu_slider_get(it->id) / SLIDER_MAX;
            SDL_FRect t = track_rect(row);
            SDL_snprintf(pct, sizeof pct, "%d%%", (int)(menu_slider_get(it->id) * 100 + 0.5f));
            text(r, row.x + 14, row.y, row.h, it->label);
            fill(r, t, 90, 95, 102, 255);
            fill(r, (SDL_FRect){t.x, t.y, t.w * v, t.h}, 120, 200, 90, 255);
            fill(r, (SDL_FRect){t.x + t.w * v - 5, t.y - 6, 10, 16}, 235, 235, 235, 255);
            text(r, t.x + t.w + 12, row.y, row.h, pct);
        } else {
            if (it->kind != K_ACTION && menu_checked(it->id)) {
                if (it->kind == K_CHECK) check_mark(r, row.x + 12, row.y + row.h / 2 - 6);
                else fill(r, (SDL_FRect){row.x + 13, row.y + row.h / 2 - 4, 8, 8},
                          120, 200, 90, 255);
            }
            text(r, row.x + 34, row.y, row.h, it->label);
            if (it->key)
                text_c(r, row.x + row.w - PAD - text_w(it->key), row.y, row.h, it->key, 160);
        }
    }
}
