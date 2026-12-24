// SDL's source includes this file to learn what the system has. SDL brings such settings for
// all systems except for Linux.
#ifndef sdlSettings
#define sdlSettings

#include <SDL3/SDL_platform_defines.h>

#ifdef SDL_PLATFORM_LINUX
#include "linux.h"
#else
#include "../SDL/include/build_config/SDL_build_config.h"
#endif

// Visual Studio has the headers for Microsoft's GameInput, and other compilers do not. Games should be the same
// with all of them, so SDL never uses it. Gamepads and mice work with the other ways that Windows has.
#undef HAVE_GAMEINPUT_H
#undef SDL_JOYSTICK_GAMEINPUT

// Android itself knows gamepads. SDL's own way to them there is in C++, and asks players for Bluetooth.
#ifdef SDL_PLATFORM_ANDROID
#undef SDL_JOYSTICK_HIDAPI
#define SDL_HIDAPI_DISABLED 1
#endif

#endif
