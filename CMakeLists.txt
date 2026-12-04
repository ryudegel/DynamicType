cmake_minimum_required(VERSION 3.16)
project(dss_multilang_shm LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

if(MSVC)
    add_compile_options(/utf-8 /O2 /W3 /EHsc)
else()
    add_compile_options(-O3 -Wall -Wextra)
endif()

# Boost headers are ONLY required to compile src/DssShmDataStore.cpp inside dss_core.
# User applications linking against dss_core do NOT require Boost headers!
set(DSS_BOOST_INCLUDE_DIR "" CACHE PATH "Directory containing boost/version.hpp")
if(NOT DSS_BOOST_INCLUDE_DIR)
    find_path(DSS_BOOST_HEADERS_AUTO NAMES boost/version.hpp)
    set(DSS_BOOST_INCLUDE_DIR "${DSS_BOOST_HEADERS_AUTO}")
endif()
foreach(header boost/version.hpp boost/interprocess/managed_shared_memory.hpp boost/multi_index_container.hpp)
    if(NOT EXISTS "${DSS_BOOST_INCLUDE_DIR}/${header}")
        message(FATAL_ERROR "Missing ${header}; set DSS_BOOST_INCLUDE_DIR to the Boost header root")
    endif()
endforeach()
message(STATUS "Boost headers only: ${DSS_BOOST_INCLUDE_DIR}")

add_library(dss_core SHARED
    src/CShmRobustMutex.cpp
    src/CShmEventBus.cpp
    src/CTypeRegistry.cpp
    src/CDynamicInstance.cpp
    src/DssShmDataStore.cpp
    src/DssUdpIpcAndAgent.cpp
    src/dss_c_api.cpp
)
target_compile_definitions(dss_core PRIVATE DSS_CORE_EXPORTS)
target_include_directories(dss_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(dss_core SYSTEM PRIVATE "${DSS_BOOST_INCLUDE_DIR}")
target_compile_definitions(dss_core PRIVATE BOOST_ALL_NO_LIB)
if(WIN32)
    target_compile_definitions(dss_core PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(dss_core PRIVATE ws2_32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(dss_core PRIVATE Threads::Threads rt)
endif()

add_executable(verify_all_rules verify_all_rules.cpp)
target_link_libraries(verify_all_rules PRIVATE dss_core)

add_executable(dss_cli main.cpp)
target_link_libraries(dss_cli PRIVATE dss_core)

add_executable(dss_bench bench.cpp)
target_link_libraries(dss_bench PRIVATE dss_core)

add_executable(dss_bench_store tests/bench_store.cpp)
target_link_libraries(dss_bench_store PRIVATE dss_core)

enable_testing()
add_test(NAME dss_regression COMMAND verify_all_rules)
add_test(NAME dss_store_baseline COMMAND dss_bench_store)
set_tests_properties(dss_regression dss_store_baseline PROPERTIES RUN_SERIAL TRUE TIMEOUT 180)

# Regression checks must remain active in optimized builds.
if(MSVC)
    target_compile_options(verify_all_rules PRIVATE /UNDEBUG)
else()
    target_compile_options(verify_all_rules PRIVATE -UNDEBUG)
endif()

add_executable(dss_bench_store_scale tests/bench_store_scale.cpp)
target_link_libraries(dss_bench_store_scale PRIVATE dss_core)
foreach(n IN ITEMS 10000 100000 1000000)
    foreach(cond IN ITEMS 0 1 2 3 4)
        add_test(NAME dss_store_${n}_cond${cond}
                 COMMAND dss_bench_store_scale ${n} 256 ${cond})
        set_tests_properties(dss_store_${n}_cond${cond}
                             PROPERTIES RUN_SERIAL TRUE TIMEOUT 600)
    endforeach()
endforeach()

add_executable(dss_verify_umaa tests/verify_umaa.cpp)
target_link_libraries(dss_verify_umaa PRIVATE dss_core)

add_executable(dss_bench_multiprocess tests/bench_multiprocess.cpp)
target_link_libraries(dss_bench_multiprocess PRIVATE dss_core)
if(NOT WIN32)
    target_link_libraries(dss_bench_multiprocess PRIVATE Threads::Threads)
endif()
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    foreach(apps IN ITEMS 1 10 30 50 100 150)
        foreach(topics IN ITEMS 1 10 50 150)
            add_test(NAME dss_mp_${apps}_topics${topics}
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench_multiprocess.py"
                $<TARGET_FILE:dss_bench_multiprocess> ${apps} ${topics})
            set_tests_properties(dss_mp_${apps}_topics${topics} PROPERTIES RUN_SERIAL TRUE TIMEOUT 600)
        endforeach()
    endforeach()
endif()

if(Python3_Interpreter_FOUND)
    foreach(apps IN ITEMS 1 10 30 50 100 150)
        foreach(topics IN ITEMS 1 10 50 150)
            foreach(op IN ITEMS insert update key cond delete)
                add_test(NAME dss_crud_${apps}_topics${topics}_${op}
                    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/bench_multiprocess.py"
                    $<TARGET_FILE:dss_bench_multiprocess> ${apps} ${topics} ${op})
                set_tests_properties(dss_crud_${apps}_topics${topics}_${op} PROPERTIES RUN_SERIAL TRUE TIMEOUT 600)
            endforeach()
        endforeach()
    endforeach()
endif()

add_executable(dss_bench_parser tests/bench_parser.cpp)
target_link_libraries(dss_bench_parser PRIVATE dss_core)
add_test(NAME dss_parser_baseline COMMAND dss_bench_parser)
set_tests_properties(dss_parser_baseline PROPERTIES TIMEOUT 180)
