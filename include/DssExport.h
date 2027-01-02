#ifndef DSS_PUBLIC_DSSEXPORT_H
#define DSS_PUBLIC_DSSEXPORT_H

// Shared library symbol export/import macro for Linux (.so) & Windows (.dll).
// Build library with -DDSS_CORE_EXPORTS (set automatically by CMake target dss_core).
// Define DSS_STATIC_LIB when linking statically.

#if defined(DSS_STATIC_LIB)
    #define DSS_API
#elif defined(_WIN32)
    #if defined(DSS_CORE_EXPORTS)
        #define DSS_API __declspec(dllexport)
    #else
        #define DSS_API __declspec(dllimport)
    #endif
#elif defined(__GNUC__) || defined(__clang__)
    #define DSS_API __attribute__((visibility("default")))
#else
    #define DSS_API
#endif

// Silence MSVC C4251/C4275 warnings for STL members in exported classes under uniform CRT (/MD)
#if defined(_MSC_VER)
    #define DSS_PUSH_DLL_WARNINGS \
        __pragma(warning(push)) \
        __pragma(warning(disable : 4251 4275))
    #define DSS_POP_DLL_WARNINGS \
        __pragma(warning(pop))
#else
    #define DSS_PUSH_DLL_WARNINGS
    #define DSS_POP_DLL_WARNINGS
#endif

#endif // DSS_PUBLIC_DSSEXPORT_H
