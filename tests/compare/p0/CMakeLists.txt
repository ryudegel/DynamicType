# The control links the unmodified library. The sibling target below has a
# distinct DLL name and all its probes live under the build directory.
add_executable(lookup lookup.cpp)
add_dependencies(lookup key_model)
target_include_directories(lookup PRIVATE "${CMAKE_BINARY_DIR}")
target_link_libraries(lookup PRIVATE dss_core Threads::Threads)

set(source "${root}")
set(instrument "${CMAKE_CURRENT_SOURCE_DIR}/instrument.py")
if(DSS_P1_SOURCE)
    set(source "${DSS_P1_SOURCE}")
elseif(DSS_P3_SOURCE)
    set(source "${DSS_P3_SOURCE}")
endif()
if(DSS_P1_SOURCE OR DSS_P3_SOURCE)
    # Use the injection sites that belong to the pinned store.
    set(instrument "${source}/tests/compare/p0/instrument.py")
endif()
set(backend native)
set(overlay "${CMAKE_CURRENT_BINARY_DIR}/instrumented")
set(inputs "${keys_header}")
set(outputs "${overlay}/DssShmDataStore.h" "${overlay}/DssShmDataStore.cpp" "${overlay}/Keys.hpp")
if(DSS_REFERENCE_SOURCE)
    set(source "${DSS_REFERENCE_SOURCE}")
    set(backend boost)
    target_compile_definitions(lookup PRIVATE DSS_REFERENCE_STORE)
else()
    list(APPEND inputs "${source}/src/NativeTable.cpp")
    list(APPEND outputs "${overlay}/NativeTable.cpp")
endif()

add_custom_command(OUTPUT ${outputs}
    COMMAND "${Python3_EXECUTABLE}" "${instrument}"
            "${source}" "${keys_header}" "${overlay}" "${backend}"
    DEPENDS key_model "${instrument}" ${inputs}
            "${source}/src/DssShmDataStore.cpp" "${source}/include/DssShmDataStore.h"
    VERBATIM)
add_custom_target(lookup_overlay DEPENDS ${outputs})
add_library(dss_p0 SHARED trace.cpp ${outputs}
    "${source}/src/CShmRobustMutex.cpp"
    "${source}/src/CDynamicInstance.cpp"
    "${source}/src/CTypeRegistry.cpp")
add_dependencies(dss_p0 lookup_overlay)
target_include_directories(dss_p0 PUBLIC "${overlay}" "${source}/include" "${CMAKE_CURRENT_SOURCE_DIR}"
                                  PRIVATE "${source}/src")
target_compile_definitions(dss_p0 PRIVATE DSS_CORE_EXPORTS PUBLIC DSS_P0)
target_link_libraries(dss_p0 PRIVATE Threads::Threads)
set_target_properties(dss_p0 PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
if(DSS_REFERENCE_SOURCE)
    target_compile_definitions(dss_p0 PUBLIC DSS_REFERENCE_STORE)
    target_include_directories(dss_p0 SYSTEM PRIVATE "${DSS_REFERENCE_HEADERS}")
else()
    target_sources(dss_p0 PRIVATE "${source}/src/NativeMapping.cpp")
endif()
if(WIN32)
    target_compile_definitions(dss_p0 PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(dss_p0 PRIVATE ws2_32)
else()
    target_link_libraries(dss_p0 PRIVATE rt)
endif()

add_executable(lookup_trace lookup.cpp)
add_dependencies(lookup_trace lookup_overlay)
target_link_libraries(lookup_trace PRIVATE dss_p0 Threads::Threads)
add_executable(key_read_trace ../p2_key.cpp)
add_dependencies(key_read_trace lookup_overlay)
target_link_libraries(key_read_trace PRIVATE dss_p0 Threads::Threads)
foreach(target IN ITEMS lookup lookup_trace key_read_trace dss_p0)
    if(MSVC)
        target_compile_options(${target} PRIVATE /utf-8 /EHsc /W4)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
endforeach()
