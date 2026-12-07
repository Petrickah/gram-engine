#pragma once

// Including this header turns the translation unit into the app's entry point
// (defines main/WinMain). A build that never includes it has no entry point,
// so its CMake target must be a static library instead of an executable.
#include "Gram/Common.hpp"

// mingw builds enter through WinMain; MSVC doesn't: the game is a console application in Debug and
// Release, entered through main, and in Final a windows-subsystem one told to start at main all the
// same (/ENTRY:mainCRTStartup, GramEngine/CMakeLists.txt). It also keeps <windows.h> out of every
// translation unit that includes this header, and with it the min/max macros that break
// std::min/std::max.
#if defined(_WIN32) && !defined(_MSC_VER)
    #define GRAM_WINMAIN_ENTRY
#endif

#ifdef GRAM_WINMAIN_ENTRY
    #ifndef NOMINMAX
    #define NOMINMAX
    #endif
    // Lowercase: mingw's header is installed as "windows.h", and unlike
    // Windows/MSVC, cross-compiling from Linux hits a case-sensitive filesystem.
    #include <windows.h>

    // Set up by the CRT before WinMain runs, same argc/argv a classic main
    // would get — avoids hand-parsing lpCmdLine (which also drops argv[0]).
    extern "C" {
        extern int __argc;
        extern char** __argv;
    }
#endif

GRAM_NAMESPACE_BEGIN
extern std::shared_ptr<Gram::Application> CreateApplication(int argc, char** argv);
GRAM_NAMESPACE_END

// The application, made again for as long as it asks for a restart (Application::RequestRestart): each one is
// destroyed (window, renderer, World) before the next is made.
inline int RunApplications(int argc, char** argv)
{
    bool restart = false;
    do
    {
        std::shared_ptr<Gram::Application> app = Gram::CreateApplication(argc, argv);
        if (!app) return 1;

        app->Run();
        restart = app->IsRestartRequested();
    }
    while (restart);

    return 0;
}

#ifdef GRAM_WINMAIN_ENTRY
int APIENTRY WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow)
{
    return RunApplications(__argc, __argv);
}
#else
int main(int argc, char** argv)
{
    return RunApplications(argc, argv);
}
#endif
