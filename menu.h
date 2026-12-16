#pragma once
#include <SDL3/SDL.h>

#define MENU_BAR_H 30

typedef enum {
    M_NONE, M_FULLSCREEN, M_START_FULLSCREEN, M_STATS, M_BAR, M_QUIT,
    M_720P60, M_1080P30, M_MUTE, M_VOLUME,
} MenuId;

// Supplied by main.c
bool menu_checked(MenuId id);
void menu_activate(MenuId id);
float menu_slider_get(MenuId id);                   // 0..1.5
void menu_slider_set(MenuId id, float v, bool done); // done: drag finished

void menu_init(SDL_Renderer *r);
void menu_shutdown(void);
bool menu_is_open(void);
void menu_close(void);
// Returns true if the menu used the event (the caller should ignore it).
bool menu_event(const SDL_Event *e, bool visible, int width);
void menu_draw(SDL_Renderer *r, int width);
