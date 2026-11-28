#pragma once
#include <stdint.h>
typedef int64_t SDL_FingerID; typedef int64_t SDL_TouchID;
typedef struct SDL_Window SDL_Window;
typedef struct { uint32_t type; struct { SDL_TouchID touchId; SDL_FingerID fingerId; float x,y,dx,dy,pressure; uint32_t windowID; } tfinger; } SDL_Event;
#define SDL_FINGERDOWN 1
#define SDL_FINGERUP 2
#define SDL_FINGERMOTION 3
#define SDLCALL
typedef int (SDLCALL *SDL_EventFilter)(void*, SDL_Event*);
void SDL_AddEventWatch(SDL_EventFilter f, void *u);
SDL_Window *SDL_GetWindowFromID(uint32_t id);
void SDL_GetWindowSize(SDL_Window *w, int *ww, int *wh);
