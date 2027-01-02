# Use the same speed settings for the standalone build and every comparison
# backend. Leave a parent project's configuration and sanitizer builds alone.
if(NOT CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR OR DSS_SANITIZE)
    return()
endif()

get_property(dss_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
if(NOT dss_multi_config AND "${CMAKE_BUILD_TYPE}" STREQUAL "")
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build configuration" FORCE)
endif()

# Standard Release toolchains usually provide these flags already.
if(MSVC)
    if(NOT CMAKE_CXX_FLAGS_RELEASE MATCHES "(^| )[/-]O2( |$)")
        add_compile_options("$<$<CONFIG:Release>:/O2>")
    endif()
elseif(CMAKE_CXX_COMPILER_ID MATCHES "^(GNU|Clang|AppleClang)$")
    if(NOT CMAKE_CXX_FLAGS_RELEASE MATCHES "(^| )-O3( |$)")
        add_compile_options("$<$<CONFIG:Release>:-O3>")
    endif()
endif()
