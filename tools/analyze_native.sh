#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
clang-tidy --quiet -p "${1:-build/native}" \
    --checks='-*,clang-analyzer-core.*,clang-analyzer-cplusplus.*,clang-analyzer-unix.*,bugprone-branch-clone,bugprone-sizeof-expression,bugprone-suspicious-memset-usage,bugprone-narrowing-conversions,bugprone-use-after-move,bugprone-unchecked-optional-access,bugprone-macro-parentheses,bugprone-undefined-memory-manipulation,bugprone-exception-escape,cppcoreguidelines-pro-type-const-cast,cppcoreguidelines-pro-type-cstyle-cast,cppcoreguidelines-pro-type-reinterpret-cast,cppcoreguidelines-pro-type-member-init,cert-err33-c,cert-err34-c,cert-dcl21-cpp,cert-dcl50-cpp,cert-mem57-cpp' \
    --warnings-as-errors='*' \
    --header-filter='.*(NativeMapping|NativeTable|DssShmDataStore|CShmRobustMutex|CShmEventBus|DssUdpIpcAndAgent)\.h(pp)?$' \
    src/NativeTable.cpp src/NativeMapping.cpp src/DssShmDataStore.cpp \
    src/CShmRobustMutex.cpp src/CShmEventBus.cpp src/DssUdpIpcAndAgent.cpp
