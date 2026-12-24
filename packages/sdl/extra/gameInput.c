// SDL can read mice and keyboards with Microsoft's GameInput, in 'SDL_windowsgameinput.cpp'. The settings turn that
// off, and then all that file does is what is here. So no C++ is needed.
#include "SDL_internal.h"

#include "video/SDL_sysvideo.h"
#include "video/windows/SDL_windowsgameinput.h"

bool WIN_InitGameInput(SDL_VideoDevice *device)
{
    return SDL_Unsupported();
}

bool WIN_UpdateGameInputEnabled(SDL_VideoDevice *device)
{
    return SDL_Unsupported();
}

void WIN_UpdateGameInput(SDL_VideoDevice *device)
{
}

void WIN_QuitGameInput(SDL_VideoDevice *device)
{
}
