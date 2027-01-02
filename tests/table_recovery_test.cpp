// Only this executable compiles the table with DSS_NATIVE_FAULT_TEST.
#include "CShmRobustMutex.h"
#include "NativeTable.hpp"
#include <cerrno>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>
#if defined(_WIN32)
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using DSS::native::Bytes;
using DSS::native::Conditions;
using DSS::native::Mapping;
using DSS::native::Table;
using DSS::CShmRobustLockGuard;
using DSS::CShmRobustMutex;

constexpr std::size_t capacity{256U * 1024U};
const Bytes small(2048U, 63U);
const Bytes replacement(2048U, 72U);
const Bytes large(65536U, 51U);
const Bytes nextLarge(65536U, 10U);
const Bytes good(65000U, 12U);
const Bytes changed(70001U, 17U);
const Conditions oldIndex{Bytes{1U}, Bytes{5U}, {}, {}};
const Conditions newIndex{Bytes{2U}, Bytes{5U}, {}, {}};

void require(bool condition, const char* text)
{
    if (!condition) {
        throw std::runtime_error{text};
    }
}

struct Names final {
    const std::string segment{"dss_crash_check_" + std::to_string(CShmRobustMutex::current_pid())};
    const std::string mutex{segment + "_mtx"};
    ~Names()
    {
        static_cast<void>(Mapping::remove(segment));
        static_cast<void>(CShmRobustMutex::remove(mutex));
    }
};

[[noreturn]] void child_work(const std::string& segment, const char* phase, bool erase)
{
    const bool copy{std::string{phase}.compare(0U, 6U, "large-") == 0};
    Table::setTestInterruption(copy ? &phase[6] : phase);
    CShmRobustMutex mutex{segment + "_mtx"};
    const CShmRobustLockGuard held{mutex};
    Table t;
    t.open(segment, capacity);
    if (std::string{phase}.compare(0U, 5U, "undo-") == 0) {
        static_cast<void>(t.upsert("small", Bytes{0U}, oldIndex, 2U, replacement));
    } else if (copy) {
        static_cast<void>(t.upsert("large", Bytes{0U}, oldIndex, 2U, nextLarge));
    } else if (erase) {
        static_cast<void>(t.erase("data", 2U, Bytes{5U}));
    } else {
        static_cast<void>(t.upsert("data", Bytes{0U}, newIndex, 2U, changed));
    }
    // Distinct from the forced exit at the requested fault point.
    std::_Exit(75);
}

void interrupt(const char* program, const Names& names, const char* phase, bool erase)
{
#if defined(_WIN32)
    // The parent keeps both kernel objects open while the child exits
    // without releasing the mutex. The next wait must see WAIT_ABANDONED.
    const char* const args[] = {"table_recovery_test", "--child", names.segment.c_str(),
                                phase, erase ? "erase" : "write", nullptr};
    const auto status = ::_spawnv(_P_WAIT, program, args);
    require(status == 73, "child failed to reach the Windows fault point");
#else
    static_cast<void>(program);
    const pid_t child{::fork()};
    require(child >= 0, "fork");
    if (child == 0) {
        child_work(names.segment, phase, erase);
    }
    int status{0};
    pid_t done{};
    do {
        done = ::waitpid(child, &status, 0);
    } while ((done == -1) && (errno == EINTR));
    require((done == child) && WIFEXITED(status) && (WEXITSTATUS(status) == 73), "fault point");
#endif
}

void verify(Table& table, CShmRobustMutex& mutex, bool updated)
{
    const CShmRobustLockGuard lock{mutex};
    require(lock.recovered(), "owner death");
    Bytes data{};
    require(table.select("data", Table::primary, Bytes{0U}, nullptr, &data) == 1U, "primary");
    require(data == (updated ? changed : good), "torn payload");
    require(table.select("data", 1U, Bytes{1U}, nullptr, nullptr) == (updated ? 1U : 2U), "old index");
    require(table.select("data", 1U, Bytes{2U}, nullptr, nullptr) == (updated ? 1U : 0U), "new index");
    require(table.select("data", 2U, Bytes{5U}, nullptr, nullptr) == 2U, "shared index");
}
void checkBodyUpdate(const char* program, const Names& names, Table& table,
                     CShmRobustMutex& mutex, const std::size_t initial)
{
    for (const auto* const stage : {"undo-prepared", "undo-partial", "undo-written",
                                    "undo-committed", "undo-reclaim"}) {
        std::size_t remaining{0U};
        {
            const CShmRobustLockGuard lock{mutex};
            require(table.upsert("small", {0U}, oldIndex, 2U, small), "small insert");
            require(table.upsert("small", {1U}, oldIndex, 2U, good), "neighbour insert");
            remaining = table.available();
        }
        interrupt(program, names, stage, false);
        if (std::string{stage} == "undo-partial") {
            interrupt(program, names, "rebuild", false);
        }
        const CShmRobustLockGuard lock{mutex};
        require(lock.recovered(), "body update owner death");
        Bytes data;
        const bool committed = (std::string{stage} == "undo-committed") ||
                               (std::string{stage} == "undo-reclaim");
        require(table.select("small", Table::primary, {0U}, nullptr, &data) == 1U &&
                data == (committed ? replacement : small), "torn small payload");
        require(table.select("small", Table::primary, {1U}, nullptr, &data) == 1U &&
                data == good, "neighbour changed");
        require(table.select("small", 1U, oldIndex[0], nullptr, nullptr) == 2U &&
                table.select("small", 2U, oldIndex[1], nullptr, nullptr) == 2U &&
                table.available() == remaining, "lost indexes or pages");
        require(table.erase("small", 1U, oldIndex[0]) == 2U &&
                table.available() == initial, "body update reclamation");
    }
}

void checkLargeUpdate(const char* program)
{
    for (const auto* const stage : {"large-copy", "large-redirect", "large-before",
                                    "large-after", "large-release"}) {
        // Each case needs two contiguous runs, independent of how an
        // older writer split the free list in the fragmentation tests.
        const Names names{"dss_crash_" + std::to_string(CShmRobustMutex::current_pid()) + "_" + stage};
        CShmRobustMutex mutex{names.mutex};
        Table table{};
        std::size_t initial{0U};
        std::size_t remaining{0U};
        {
            const CShmRobustLockGuard lock{mutex};
            table.open(names.segment, capacity);
            initial = table.available();
            require(table.upsert("large", {0U}, oldIndex, 2U, large), "large insert");
            require(table.upsert("large", {1U}, oldIndex, 2U, small), "index neighbour");
            remaining = table.available();
        }
        interrupt(program, names, stage, false);
        const CShmRobustLockGuard lock{mutex};
        require(lock.recovered(), "large update owner death");
        const bool committed = (std::string{stage} == "large-after") ||
                               (std::string{stage} == "large-release");
        Bytes data;
        require(table.select("large", Table::primary, {0U}, nullptr, &data) == 1U &&
                data == (committed ? nextLarge : large), "torn large payload");
        require(table.select("large", Table::primary, {1U}, nullptr, &data) == 1U &&
                data == small, "damaged neighbour");
        require(table.select("large", 1U, oldIndex[0], nullptr, nullptr) == 2U &&
                table.select("large", 2U, oldIndex[1], nullptr, nullptr) == 2U &&
                table.available() == remaining, "large indexes or pages");
        require(table.erase("large", 1U, oldIndex.front()) == 2U &&
                table.available() == initial, "large update reclamation");
    }
}
} // namespace

int main(int argc, char* argv[]) try {
    if ((argc == 5) && (std::string{argv[1]} == "--child")) {
        child_work(argv[2], argv[3], std::string{argv[4]} == "erase");
    }
    require(argc == 1, "invalid arguments");
    const Names names{};
    CShmRobustMutex mutex{names.mutex};
    Table table{};
    std::size_t initial{0U};
    {
        const CShmRobustLockGuard lock{mutex};
        table.open(names.segment, capacity);
        initial = table.available();
        require(table.upsert("data", Bytes{0U}, oldIndex, 2U, good), "insert");
        require(table.upsert("data", Bytes{1U}, oldIndex, 2U, good), "insert");
    }
    // The new payload and index links exist but its row header is not ready.
    interrupt(argv[0], names, "indexed", false);
    verify(table, mutex, false);
    interrupt(argv[0], names, "redirect", false);
    verify(table, mutex, false);
    interrupt(argv[0], names, "chain", false);
    verify(table, mutex, false);
    interrupt(argv[0], names, "before", false);
    interrupt(argv[0], names, "rebuild", false);
    verify(table, mutex, false);
    interrupt(argv[0], names, "after", false);
    verify(table, mutex, true);
    // The old 65k hole is too small for the next 70k value. Crash once
    // while linking a fragmented write, then while retiring its predecessor.
    interrupt(argv[0], names, "linked", false);
    verify(table, mutex, true);
    interrupt(argv[0], names, "release", false);
    verify(table, mutex, true);
    interrupt(argv[0], names, "during-erase", true);
    verify(table, mutex, true);
    interrupt(argv[0], names, "before", true);
    verify(table, mutex, true);
    interrupt(argv[0], names, "release", true);
    {
        const CShmRobustLockGuard lock{mutex};
        require(lock.recovered(), "erase owner death");
        require(table.select("data", Table::all, {}, nullptr, nullptr) == 0U, "batch delete");
        require(table.available() == initial, "lost pages");
    }
    {
        const CShmRobustLockGuard lock{mutex};
        require(table.upsert("data", Bytes{0U}, oldIndex, 2U, good), "reuse recovered range");
        require(table.upsert("data", Bytes{1U}, oldIndex, 2U, good), "reuse recovered range");
    }
    interrupt(argv[0], names, "after", true);
    {
        const CShmRobustLockGuard lock{mutex};
        require(lock.recovered() && table.available() == initial, "post-publication cleanup");
        require(table.select("data", Table::all, {}, nullptr, nullptr) == 0U, "committed erase");
    }
    checkBodyUpdate(argv[0], names, table, mutex, initial);
    checkLargeUpdate(argv[0]);
    std::cout << "PASS  23 interrupted transactions/recoveries, no torn reads or page loss\n";
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
