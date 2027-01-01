#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
build=${1:-build/native}
if [ ! -s "$build/compile_commands.json" ]; then
    echo "Configure a Makefiles or Ninja build with CMake first" >&2
    exit 1
fi
"${CLANG_TIDY:-clang-tidy}" --quiet -p "$build" \
    --checks='-*,clang-analyzer-core.*,clang-analyzer-cplusplus.*,clang-analyzer-unix.*,bugprone-branch-clone,bugprone-sizeof-expression,bugprone-suspicious-memset-usage,bugprone-narrowing-conversions,bugprone-use-after-move,bugprone-unchecked-optional-access,bugprone-macro-parentheses,bugprone-undefined-memory-manipulation,bugprone-exception-escape,cppcoreguidelines-pro-type-const-cast,cppcoreguidelines-pro-type-cstyle-cast,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-type-member-init,readability-braces-around-statements,cppcoreguidelines-owning-memory,cert-err33-c,cert-err34-c,cert-dcl21-cpp,cert-dcl50-cpp,cert-mem57-cpp' \
    --warnings-as-errors='*' \
    --header-filter='.*(NativeMapping|NativeTable|DssShmDataStore|CShmRobustMutex|CShmEventBus|DssUdpIpcAndAgent|dss_c_api)\.h(pp)?$' \
    src/NativeTable.cpp src/NativeMapping.cpp src/DssShmDataStore.cpp \
    src/CShmRobustMutex.cpp src/CShmEventBus.cpp src/DssUdpIpcAndAgent.cpp src/dss_c_api.cpp
# These legacy translation units include the parser and full dynamic codec.
# Run the source-level cast and compound statement rules on them separately.
"${CLANG_TIDY:-clang-tidy}" --quiet -p "$build" \
    --checks='-*,readability-braces-around-statements,cppcoreguidelines-pro-type-const-cast,cppcoreguidelines-pro-type-cstyle-cast,cppcoreguidelines-pro-type-reinterpret-cast' \
    --warnings-as-errors='*' --header-filter='.*(CDynamicInstance|CTypeRegistry)\.h$' \
    src/CDynamicInstance.cpp src/CTypeRegistry.cpp
