# Using SDL3

[SDL](https://libsdl.org) opens windows, draws, plays sound and reads the keyboard, the mouse and game controllers, in the same way on Windows, macOS and Linux. This tutorial puts it into a Crucio project and links it **statically**: SDL becomes a part of your program, so there is one file to give to others and no `SDL3.dll` next to it.

Crucio compiles SDL by itself. There is no CMake, no script and no other compiler to install.

The finished project is in [examples/sdl3](../examples/sdl3).

1. [What you need](#1-what-you-need)
2. [Create a project](#2-create-a-project)
3. [Add SDL](#3-add-sdl)
4. [Open a window](#4-open-a-window)
5. [Wrap SDL](#5-wrap-sdl)
6. [Ship it](#6-ship-it)
7. [Build for another system](#7-build-for-another-system)
8. [When something does not work](#8-when-something-does-not-work)
9. [How the package works](#9-how-the-package-works)

## 1. What you need

- The `crucio` compiler. See [Getting started](../README.md#getting-started).
- The folder [packages/sdl](../packages/sdl). It is in this repository, and in every download of Crucio.

| To build on | |
| --- | --- |
| Windows | Nothing else |
| Linux | Nothing else |
| macOS | Apple's command line tools: `xcode-select --install`. Their license does not allow others to ship them |

## 2. Create a project

```
crucio create bounce
cd bounce
```

This makes the file `project.cru` and the folder `source`. Copy the folder `packages` of Crucio into it:

```
bounce
├── project.cru
├── packages
│   └── sdl         SDL 3.4.22, for all systems
└── source
    └── main.cru
```

Several projects can also share one folder. The path in the next step then leads there, such as `../packages/sdl`.

## 3. Add SDL

Replace `project.cru` with this:

```crucio-fragment
Project project = Project
{
    name = "bounce",
    outputs = [Output { name = "bounce", hasConsole = false }],
    dependencies = [Dependency { name = "sdl", path = "packages/sdl" }],
};
```

- `dependencies` names the package. It brings everything along that SDL needs: its files, the folders with its headers, and the libraries and frameworks of the system that it uses.
- `hasConsole = false` keeps Windows from opening a console next to the window.

## 4. Open a window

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

The first time, this takes about half a minute, because Crucio compiles SDL. It keeps the result for all your projects, so after that it takes a moment. An orange window appears, and closing it ends the program. In the IDE, open the folder of the project and press **Run**. After `sdl.` it suggests everything that SDL has, with the documentation from its headers.

Some things are the same for every function of SDL:

- Functions that take or return pointers are `unsafe`, because a C header does not say what happens with them.
- Pointers that SDL returns can be `null`. `?? showProblem()` handles that case, and after it the pointer can be used.
- SDL returns `false` when something fails, and the result of a function has to be used. `_ =` says that you do not need it.
- `"Hello".pointer` works because texts in the code end with a zero, as C expects. Use `operatingSystem.ZeroEndedText` for others.
- An `SDL_Event` is a union. What is in it depends on its `type`, so reading it is `unsafe` too.

SDL's own documentation applies without changes: [wiki.libsdl.org](https://wiki.libsdl.org/SDL3).

## 5. Wrap SDL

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

## 6. Ship it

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

On Linux, the program runs on every distribution with glibc 2.31 or newer, which are those since 2020. It does not matter how new the one is where you build it. Do not use `--self-contained` for Linux, because SDL has to load the libraries of the desktop.

SDL's license allows all of this, also in commercial programs. It does not ask you to mention SDL.

## 7. Build for another system

Every system can build for Windows and Linux:

```
crucio build --mode release-safe --target x86_64-windows --self-contained
crucio build --mode release-safe --target x86_64-linux
crucio build --mode release-safe --target aarch64-linux
```

The programs are in `build/x86_64-windows/release-safe` and so on. `--self-contained` makes Crucio use its own files for Windows, also where Visual Studio is installed, so the result is the same everywhere.

For macOS, build on a Mac.

The package also builds for Android, with `--target aarch64-android`. The program becomes a library, `libbounce.so`, and still needs an app around it that loads it, with the part of SDL in Java. Crucio does not make this app; a game engine or another tool has to.

## 8. When something does not work

| What you see | What to do |
| --- | --- |
| The package `sdl` is not found | `path` starts at the folder of `project.cru`. Look whether `packages/sdl/project.cru` exists there |
| `SDL3/SDL.h` cannot be found | The file is not in a project, or its `project.cru` does not have the dependency. Open the folder of the project in the IDE, and not only the file |
| Headers of Apple are missing on macOS | Run `xcode-select --install` |
| `SDL_Init` fails with *No available video device* on Linux | There is no desktop, such as in a container or over SSH. `SDL_VIDEO_DRIVER=dummy` lets the program run without a window |
| Building takes long each time | C files are compiled again only after they, their headers or the options have changed. The results are in the folder of your user for such files, so something may delete them |

## 9. How the package works

SDL has no Crucio code, and yet it is a package like any other. Its [project.cru](../packages/sdl/project.cru) has these parts, and a package for another C library needs the same ones:

```crucio-fragment
Project project = Project
{
    name = "sdl",
    version = "3.4.22",
    files = switch (target.operatingSystem)
    {
        .Windows => windowsFiles,
        .MacOs => macFiles,
        else => if (target.isAndroid) androidFiles else linuxFiles,
    },
    includeFolders = if (target.operatingSystem == .Linux && !target.isAndroid) linuxFolders else commonFolders,
    definitions = ["SDL_STATIC_LIB"],
    loadsLibraries = true,
    libraries = switch (target.operatingSystem)
    {
        .Windows => windowsLibraries,
        .MacOs => ["iconv", "objc"],
        else => if (target.isAndroid) androidLibraries else ["m"],
    },
    frameworks = macFrameworks,
};
```

- `files` are the C files of SDL, and Objective-C files for macOS. Crucio compiles them on all processors at once.
- `includeFolders` say where `import c "SDL3/SDL.h"` looks for the header, and where SDL looks for its own.
- `definitions` are macros for C.
- `loadsLibraries` says that SDL loads parts of the desktop while the program runs, such as Wayland or X11. Programs for Linux then use the C library of the system.
- `libraries` and `frameworks` are parts of the system that exist on every computer with it.

The source of SDL is unchanged. The folder `settings` has what CMake would find out about each system, and `linux` has the headers of X11, Wayland and others, so nobody has to install those. `crucio run --project tools --mode release-safe update-sdl` puts a newer version of SDL into the package.
