# Using SDL3

[SDL](https://libsdl.org) opens windows, draws, plays sound and reads the keyboard, the mouse and game controllers, in the same way on Windows, macOS and Linux. This tutorial builds it from its source, puts it into a Crucio project, and links it **statically**: SDL becomes a part of your program, so there is one file to give to others and no `SDL3.dll` next to it.

The finished project is in [examples/sdl3](../examples/sdl3).

1. [What you need](#1-what-you-need)
2. [Create a project](#2-create-a-project)
3. [Build SDL](#3-build-sdl)
4. [Tell the project about SDL](#4-tell-the-project-about-sdl)
5. [Open a window](#5-open-a-window)
6. [Wrap SDL](#6-wrap-sdl)
7. [Ship it](#7-ship-it)
8. [Build for another system](#8-build-for-another-system)
9. [When something does not work](#9-when-something-does-not-work)

## 1. What you need

- The `crucio` compiler. See [Getting started](../README.md#getting-started).
- [Git](https://git-scm.com) and [CMake](https://cmake.org) 3.16 or newer. They are needed only to build SDL.
- A C compiler, also only for SDL:

| System | |
| --- | --- |
| Windows | [Visual Studio](https://visualstudio.microsoft.com) or its Build Tools, with *Desktop development with C++* |
| macOS | The command line tools: `xcode-select --install` |
| Linux | GCC or Clang, and the headers below |

On Linux, SDL looks at which headers are there, and leaves out what it cannot find. Without those of X11 and Wayland, it builds but cannot open a window. On Debian and Ubuntu:

```
sudo apt-get install build-essential git cmake libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev \
    libxfixes-dev libxss-dev libxtst-dev libxkbcommon-dev libwayland-dev wayland-protocols libdecor-0-dev \
    libegl-dev libgl-dev libdbus-1-dev libibus-1.0-dev libudev-dev libasound2-dev libpulse-dev libpipewire-0.3-dev
```

## 2. Create a project

```
crucio create bounce
cd bounce
```

This makes the file `project.cru` and the folder `source`. SDL will go into a new folder `external`:

```
bounce
├── project.cru
├── source
│   └── main.cru
└── external
    ├── windows     SDL for Windows
    ├── macos       SDL for macOS
    └── linux       SDL for Linux
```

You need only the folder of the system that you build for.

## 3. Build SDL

Run these commands in the folder of the project. The first one gets the source of SDL 3.4.22, and the others build it and copy the result into `external`. This takes a few minutes, and only has to be done once.

**Windows**

```
git clone --depth 1 --branch release-3.4.22 https://github.com/libsdl-org/SDL.git build/sdl
cmake -S build/sdl -B build/sdl-build -DSDL_STATIC=ON -DSDL_SHARED=OFF -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_POLICY_DEFAULT_CMP0091=NEW -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded
cmake --build build/sdl-build --config Release --parallel
cmake --install build/sdl-build --config Release --prefix external/windows
```

**macOS**

```
git clone --depth 1 --branch release-3.4.22 https://github.com/libsdl-org/SDL.git build/sdl
cmake -S build/sdl -B build/sdl-build -DSDL_STATIC=ON -DSDL_SHARED=OFF -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_BUILD_TYPE=Release
cmake --build build/sdl-build --parallel
cmake --install build/sdl-build --prefix external/macos
```

**Linux**

```
git clone --depth 1 --branch release-3.4.22 https://github.com/libsdl-org/SDL.git build/sdl
cmake -S build/sdl -B build/sdl-build -DSDL_STATIC=ON -DSDL_SHARED=OFF -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_BUILD_TYPE=Release
cmake --build build/sdl-build --parallel
cmake --install build/sdl-build --prefix external/linux
```

What the options do:

| Option | |
| --- | --- |
| `SDL_STATIC=ON`, `SDL_SHARED=OFF` | Builds the library that becomes a part of the program, and not the one that stays a separate file |
| `CMAKE_BUILD_TYPE=Release`, `--config Release` | Makes SDL fast. Visual Studio wants to know it when building, and the others before |
| `CMAKE_INSTALL_LIBDIR=lib` | Some distributions of Linux would use `lib64` |
| `CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded` | Also puts the C library of Visual Studio into the program, as Crucio does. Without it, people would have to install the Visual C++ Redistributable |

There are now two things in `external`: the headers in `include/SDL3`, and the library in `lib`. It is called `SDL3-static.lib` on Windows and `libSDL3.a` elsewhere.

## 4. Tell the project about SDL

Replace `project.cru` with this:

```crucio-fragment
Project project = Project
{
    name = "bounce",
    outputs = [Output { name = "bounce", hasConsole = false }],
    includeFolders = switch (target.operatingSystem)
    {
        .Windows => ["external/windows/include"],
        .MacOs => ["external/macos/include"],
        else => ["external/linux/include"],
    },
    files = switch (target.operatingSystem)
    {
        .Windows => ["external/windows/lib/SDL3-static.lib"],
        .MacOs => ["external/macos/lib/libSDL3.a"],
        else => ["external/linux/lib/libSDL3.a"],
    },
    libraries = switch (target.operatingSystem)
    {
        .Windows => windowsLibraries,
        .MacOs => ["iconv", "objc"],
        else => ["m"],
    },
    frameworks = macLibraries,
};

[]string windowsLibraries = [
    "user32", "gdi32", "shell32", "advapi32", "winmm", "imm32", "ole32", "oleaut32", "version", "uuid", "setupapi",
    "cfgmgr32", "dinput8",
];

[]string macLibraries = [
    "Cocoa", "Carbon", "Foundation", "IOKit", "CoreVideo", "CoreMedia", "CoreAudio", "AudioToolbox", "AVFoundation",
    "CoreHaptics", "GameController", "ForceFeedback", "Metal", "QuartzCore", "UniformTypeIdentifiers",
];
```

- `hasConsole = false` keeps Windows from opening a console next to the window.
- `includeFolders` says where `import c "SDL3/SDL.h"` looks for the header.
- `files` has the library. Everything in this list becomes a part of the program, which is what makes the link static.
- `libraries` and `frameworks` are parts of the system that SDL itself uses. They exist on every computer with that system. A static library cannot bring this list along, so the program has to name them. `frameworks` only matter on macOS.

You may want to keep `external` out of Git, because everybody can build it again: put `build/` and `external/` into the file `.gitignore`.

## 5. Open a window

This is the smallest useful program. Put it into `source/main.cru`:

```crucio-fragment
import c "SDL3/SDL.h" as sdl;
import std.processes;

void main()
{
    if (!sdl.SDL_Init(sdl.SDL_INIT_VIDEO))
    {
        showProblem();
    }
    defer sdl.SDL_Quit();

    val window = unsafe sdl.SDL_CreateWindow("Hello".pointer, 800, 600, sdl.SDL_WINDOW_RESIZABLE) ?? showProblem();
    defer unsafe sdl.SDL_DestroyWindow(window);
    val renderer = unsafe sdl.SDL_CreateRenderer(window, null) ?? showProblem();
    defer unsafe sdl.SDL_DestroyRenderer(renderer);
    _ = unsafe sdl.SDL_SetRenderVSync(renderer, 1);

    while (true)
    {
        var event = sdl.SDL_Event { type = 0 };
        while (unsafe sdl.SDL_PollEvent(&var event))
        {
            if (unsafe event.type == sdl.SDL_EVENT_QUIT)
            {
                return;
            }
        }
        unsafe
        {
            _ = sdl.SDL_SetRenderDrawColor(renderer, 240, 130, 60, 255);
            _ = sdl.SDL_RenderClear(renderer);
            _ = sdl.SDL_RenderPresent(renderer);
        }
    }
}

never showProblem()
{
    unsafe
    {
        _ = sdl.SDL_ShowSimpleMessageBox(sdl.SDL_MESSAGEBOX_ERROR, "Something went wrong".pointer, sdl.SDL_GetError(), null);
    }
    processes.exitProgram(1);
}
```

Then start it:

```
crucio run
```

An orange window appears, and closing it ends the program. In the IDE, open the folder of the project and press **Run**. After `sdl.` it suggests everything that SDL has, with the documentation from its headers.

Some things are the same for every function of SDL:

- Functions that take or return pointers are `unsafe`, because a C header does not say what happens with them.
- Pointers that SDL returns can be `null`. `?? showProblem()` handles that case, and after it the pointer can be used.
- SDL returns `false` when something fails, and the result of a function has to be used. `_ =` says that you do not need it.
- `"Hello".pointer` works because texts in the code end with a zero, as C expects. Use `operatingSystem.ZeroEndedText` for others.
- An `SDL_Event` is a union. What is in it depends on its `type`, so reading it is `unsafe` too.

SDL's own documentation applies without changes: [wiki.libsdl.org](https://wiki.libsdl.org/SDL3).

## 6. Wrap SDL

A larger program should not have `unsafe` everywhere. Put the calls into a module of your own, with types that cannot be used in a wrong way. The [example](../examples/sdl3/source/window.cru) has a `Window` that is a resource, so forgetting to close it does not compile:

```crucio-fragment
pub resource struct Window
{
    *var sdl.SDL_Window handle;
    *var sdl.SDL_Renderer renderer;

    pub WindowError!Self open(string title, int32 width, int32 height) { … }
    pub ?Event nextEvent(*self) { … }
    pub void clear(*self, Color color) { … }
    pub void show(*self) { … }
    pub void release(self) { … }
}
```

Its events are an enum, so a key can only be read from an event that has one. The rest of the program is then plain Crucio:

```crucio-fragment
switch (screen.nextEvent() ?? break)
{
    .Close => return 0,
    .KeyPressed(key) => { if (key == keys.SDLK_ESCAPE) { return 0; } },
    .MousePressed(mouseX, mouseY) => { x = mouseX; y = mouseY; },
}
```

To try it, copy the folder `source` of the example over yours.

## 7. Ship it

```
crucio build --mode release-safe
```

The program is in `build/release-safe`. It is one file, and needs nothing else:

| System | What the program still loads |
| --- | --- |
| Windows | Only libraries that belong to Windows |
| macOS | Only frameworks that belong to macOS |
| Linux | The C library. SDL looks for X11, Wayland and sound when it starts, and uses what is there |

To see it for yourself, run `dumpbin /dependents bounce.exe` on Windows, `otool -L bounce` on macOS, or `ldd bounce` on Linux. SDL must not be in the list.

On Linux, a program runs on distributions that are as new as the one it was built on, or newer. So build on the oldest one that you want to support. Do not use `--self-contained` with SDL on Linux, because SDL has to load the libraries of the desktop.

SDL's license allows all of this, also in commercial programs. It does not ask you to mention SDL.

## 8. Build for another system

Crucio can build for Windows on Linux or macOS. SDL has to be built for Windows too, with the compiler of [mingw-w64](https://www.mingw-w64.org) (`sudo apt-get install mingw-w64`, or `brew install mingw-w64`):

```
cmake -S build/sdl -B build/sdl-windows -DSDL_STATIC=ON -DSDL_SHARED=OFF -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_BUILD_TYPE=Release -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_SYSTEM_PROCESSOR=x86_64 -DCMAKE_C_COMPILER=x86_64-w64-mingw32-gcc -DCMAKE_CXX_COMPILER=x86_64-w64-mingw32-g++ -DCMAKE_RC_COMPILER=x86_64-w64-mingw32-windres
cmake --build build/sdl-windows --parallel
cmake --install build/sdl-windows --prefix external/windows
mv external/windows/lib/libSDL3.a external/windows/lib/SDL3-static.lib
crucio build --mode release-safe --target x86_64-windows
```

The last step but one gives the library the name that it has when it is built on Windows, so `project.cru` works for both.

For macOS and Linux, build on the system itself.

## 9. When something does not work

| What you see | What to do |
| --- | --- |
| `SDL3/SDL.h` cannot be found | Look whether `external/<system>/include/SDL3/SDL.h` exists. If not, `cmake --install` had another folder after `--prefix` |
| The library cannot be found | Look into `external/<system>/lib`. With `SDL_SHARED=OFF`, there is only the static one |
| Symbols are undefined, and their names start with `SDL_` | The library is missing in `files`, or was built for another processor |
| Symbols are undefined, with other names | SDL uses a part of the system that is not in `libraries` or `frameworks`. The line `Libs` in `external/<system>/lib/pkgconfig/sdl3.pc` lists all of them |
| Visual Studio complains about `RuntimeLibrary` or `LIBCMT` | SDL was built without `CMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`. Delete `build/sdl-build` and build it again |
| `SDL_Init` fails with *No available video device* on Linux | The headers of X11 and Wayland were missing when SDL was built. Install them, delete `build/sdl-build` and build it again |
| The program must become smaller | Leave out parts of SDL with options such as `-DSDL_AUDIO=OFF`, `-DSDL_JOYSTICK=OFF` or `-DSDL_CAMERA=OFF`. [ide/get_sdl.py](../ide/get_sdl.py) does this for the IDE |
