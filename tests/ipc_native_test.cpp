#include "CShmEventBus.h"
#include "DssUdpIpcAndAgent.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>
#include <utility>
#ifdef _WIN32
#include <process.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace {
using Bus = DSS::CShmEventBus;
using Mutex = DSS::CShmRobustMutex;
using Frame = DSS::UdpIpcFrame;
using Node = DSS::DssUdpNode;
using Event = DSS::ShmEvent;
using Type = DSS::ShmEventType;
using Bytes = std::vector<std::uint8_t>;

void check(bool ok, const char* reason) {
    if (!ok) {
        throw std::runtime_error(reason);
    }
}

struct Names {
    std::string name;
    std::string mutex;
    explicit Names(const std::string& id) : name(id), mutex(id + "_test") {}
    ~Names() noexcept {
        static_cast<void>(Bus::remove(name));
        static_cast<void>(Mutex::remove(mutex));
    }
};

Frame sample() {
    return {"Sensor",{0U,7U},{0U,1U,0U,0U,10U,0U,0U,0U}};
}

int child(const std::string& id, std::uint16_t port) {
    Bus bus(id);
    check(bus.capacity()==16U && bus.max_data_bytes()==256U,"existing bus geometry");
    const Frame frame = sample();
    check(bus.publish_upsert("Other",frame.pk_bytes)==2U,"unrelated topic");
    check(bus.publish_upsert(frame.topic_name,frame.pk_bytes,frame.cdr_payload)==3U,"publish from child");
    Node sender;
    check(sender.send_cdr_frame(port,frame),"send over loopback");
    Mutex mutex(id + "_test");
    mutex.lock();
    // Leave the robust mutex locked on purpose for the owner-death check.
    std::_Exit(0);
}

void launch(const char* exe, const std::string& id, std::uint16_t port) {
    const auto port_text = std::to_string(port);
#ifdef _WIN32
    const auto code = ::_spawnl(_P_WAIT,exe,"ipc_native_test","--child",id.c_str(),port_text.c_str(),
                                static_cast<const char*>(nullptr));
    check(code==0,"child process failed");
#else
    const auto pid = ::fork();
    check(pid>=0,"fork");
    if (pid==0) {
        ::execlp(exe,exe,"--child",id.c_str(),port_text.c_str(),static_cast<char*>(nullptr));
        ::_exit(127);
    }
    int status = 0;
    pid_t reaped;
    do {
        reaped = ::waitpid(pid,&status,0);
    } while ((reaped < 0) && (errno==EINTR));
    check(reaped==pid && WIFEXITED(status) && WEXITSTATUS(status)==0,"child process failed");
#endif
}

void udp_limits(Node& receiver) {
    // Exercise all zero-length fields and the largest legal IPv4 UDP frame.
    for (const Frame& boundary : {Frame{}, Frame{"A", {0U}, {}},
                                  Frame{"A", {}, Bytes(65498U, 0x55U)}}) {
        const auto bytes = boundary.pack_for_udp();
        const auto round_trip = Frame::unpack_from_udp(bytes.data(), bytes.size());
        check((round_trip.topic_name == boundary.topic_name) &&
              (round_trip.pk_bytes == boundary.pk_bytes) &&
              (round_trip.cdr_payload == boundary.cdr_payload), "UDP boundary frame");
    }
    const auto frame = sample();
    auto packet = frame.pack_for_udp();
    packet.push_back(0U);
    bool rejected = false;
    try {
        static_cast<void>(Frame::unpack_from_udp(packet.data(),packet.size()));
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    check(rejected,"reject trailing UDP bytes");
    packet.resize(8U);
    rejected = false;
    try {
        static_cast<void>(Frame::unpack_from_udp(packet.data(),packet.size()));
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    check(rejected,"reject truncated UDP bytes");
    Frame large;
    large.topic_name.assign(65536U,'x');
    check(!receiver.send_cdr_frame(receiver.port(),large),"topic length truncation");
    large.topic_name.clear();
    large.cdr_payload.resize(65500U);
    check(!receiver.send_cdr_frame(receiver.port(),large),"datagram size");
}

#ifndef _WIN32
// The test exclusively owns these quiescent V2 objects.
template<typename Open>
void check_invalid_state(const std::string& object, off_t offset, Open open) {
    const auto rejected = [&open]() {
        try {
            open();
        } catch (const std::runtime_error&) {
            return true;
        }
        return false;
    };
    const int fd = ::shm_open(object.c_str(), O_RDWR, 0);
    check(fd >= 0, "open isolated IPC object");
    const std::uint32_t invalid{99U};
    const auto written = ::pwrite(fd, &invalid, sizeof(invalid), offset);
    const int closed = ::close(fd);
    check((written == static_cast<ssize_t>(sizeof(invalid))) && (closed == 0), "write invalid IPC state");
    check(rejected(), "invalid IPC state accepted");
    const int reader = ::shm_open(object.c_str(), O_RDWR, 0);
    check(reader >= 0, "reopen isolated IPC object");
    std::uint32_t state{};
    const auto count = ::pread(reader, &state, sizeof(state), offset);
    // Retain magic and a ready flag, but truncate immediately after the flag.
    const std::uint32_t ready{2U};
    const auto restored = ::pwrite(reader, &ready, sizeof(ready), offset);
    const off_t length = offset + static_cast<off_t>(sizeof(ready));
    const int truncated = ::ftruncate(reader, length);
    const int result = ::close(reader);
    check((count == static_cast<ssize_t>(sizeof(state))) && (state == invalid), "invalid IPC state overwritten");
    check((restored == static_cast<ssize_t>(sizeof(ready))) && (truncated == 0) && (result == 0),
          "truncate IPC object");
    check(rejected(), "truncated IPC object accepted");
    const int probe = ::shm_open(object.c_str(), O_RDONLY, 0);
    check(probe >= 0, "reopen truncated IPC object");
    struct stat info{};
    const int inspected = ::fstat(probe, &info);
    const int released = ::close(probe);
    check((inspected == 0) && (released == 0) && (info.st_size == length), "truncated IPC object resized");
}

void invalid_state_test(const std::string& id) {
    const Names names(id + "_invalid");
    check(Bus::remove(names.name), "clear invalid-state bus fixture");
    check(Mutex::remove(names.mutex), "clear invalid-state mutex fixture");
    {
        Bus bus(names.name, 16U, 256U);
        Mutex mutex(names.mutex);
    }
    check_invalid_state("/dss_rmtx_" + names.mutex, 8, [&names]() { Mutex mutex(names.mutex); });
    const auto object = "/dss_evbus_v2_" + names.name;
    check_invalid_state(object, 24, [&names]() { Bus bus(names.name); });

    // Simulate a creator interrupted between ftruncate and allocation.
    const int fd = ::shm_open(object.c_str(), O_RDWR | O_TRUNC, 0);
    check(fd >= 0, "reset bus fixture");
    const int resized = ::ftruncate(fd, 4096);
    const int closed = ::close(fd);
    check((resized == 0) && (closed == 0), "prepare sparse bus");
    Bus recovered(names.name, 16U, 256U);
    check(recovered.publish_erase("Sensor", {1U}) == 1U, "recover sparse bus");
}

void inherited_owner_test(const Names& names) {
    Mutex mutex(names.mutex);
    mutex.lock();
    mutex.unlock();
    const auto pid = ::fork();
    check(pid >= 0, "fork inherited mutex");
    if (pid == 0) {
        mutex.lock();
        ::_exit(0);
    }
    int status{0};
    pid_t reaped;
    do {
        reaped = ::waitpid(pid, &status, 0);
    } while ((reaped < 0) && (errno == EINTR));
    check((reaped == pid) && WIFEXITED(status) && (WEXITSTATUS(status) == 0), "inherited owner exit");
    const bool recovered{mutex.lock_and_check_recovered()};
    mutex.unlock();
    check(recovered && (mutex.last_dead_owner_pid() == pid), "inherited mutex reported parent PID");
}
#endif

void process_test(const char* exe, const Names& names) {
    Bus bus(names.name,16U,256U);
    Mutex mutex(names.mutex);
    auto subscriber = bus.create_subscriber("Sensor",true,true);
    const auto frame = sample();
    check(bus.publish_erase("Sensor",frame.pk_bytes)==1U,"self event");
    Node receiver;
    check(receiver.is_bound() && receiver.port()!=0U,"loopback bind");
    launch(exe,names.name,receiver.port());
    Event event;
    check(subscriber.wait_pop(event,1000) && event.seq==3U && event.sender_pid!=Mutex::current_pid() &&
          event.type==Type::UPSERT && event.topic==frame.topic_name && event.key_bytes==frame.pk_bytes &&
          event.payload_bytes==frame.cdr_payload,"cross-process event and filtering");
    check(!subscriber.wait_pop(event,5),"empty bus timeout");
    Frame actual;
    check(receiver.receive_cdr_frame(actual) && actual.topic_name==frame.topic_name &&
          actual.pk_bytes==frame.pk_bytes && actual.cdr_payload==frame.cdr_payload,"UDP receive");
    udp_limits(receiver);

    bool called = false;
    mutex.set_recovery_callback([&called](std::int64_t) {
        called = true;
        throw std::runtime_error("simulated callback failure");
    });
    bool caught = false;
    try {
        DSS::CShmRobustLockGuard lock(mutex);
    } catch (const std::runtime_error&) {
        caught = true;
    }
    check(called && caught && mutex.recovery_count()==1U,"recover owner death");
    // Win32 mutexes allow recursive acquisition by the owner. A different
    // thread must acquire the lock to demonstrate callback unwind released it.
    bool acquired = false;
    std::thread contender([&mutex, &acquired]() {
        acquired = mutex.try_lock_for(std::chrono::milliseconds(500));
        if (acquired) {
            mutex.unlock();
        }
    });
    contender.join();
    check(acquired, "callback failure leaked lock");

    auto slow = bus.create_subscriber();
    for (unsigned i = 0; i<20U; ++i) {
        check(bus.publish_erase("Sensor",frame.pk_bytes)!=0U,"publish wrapped event");
    }
    std::uint64_t dropped = 0U;
    check(slow.try_pop(event,&dropped) && event.seq==8U && dropped==4U,"ring overrun counter");
    check(bus.publish(Type::UPSERT,"X",frame.pk_bytes.data(),
                      std::numeric_limits<std::size_t>::max(),nullptr,0U)==0U,"overflow request");
    bool rejected = false;
    try {
        Bus invalid(names.name,std::numeric_limits<std::uint32_t>::max(),64U);
    } catch (const std::invalid_argument&) {
        rejected = true;
    }
    check(rejected,"capacity overflow");
}

void subscriber_test(const std::string& name) {
    auto subscriber = [name]() {
        Bus owner(name,16U,256U);
        return owner.create_subscriber("Sensor");
    }();
    Bus sender(name);
    std::atomic<unsigned> got{0U};
    subscriber.start_listener([&got](const Event&) {
        static_cast<void>(got.fetch_add(1U));
    });
    auto moved = std::move(subscriber);
    check(sender.publish_erase("Sensor",{1U})!=0U,"post listener event");
    for (unsigned i=0U; i<1000U && got.load()==0U; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    moved.stop_listener();
    check(got.load()==1U,"active listener moved or bus destroyed");

    auto reader = sender.create_subscriber();
    static constexpr unsigned messages = 10000U;
    std::thread writer([&sender] {
        Bytes payload(240U);
        for (unsigned i=1U;i<=messages;++i) {
            std::fill(payload.begin(),payload.end(),static_cast<std::uint8_t>(i));
            static_cast<void>(sender.publish(Type::CUSTOM,"Sensor",Bytes{},payload,static_cast<std::uint16_t>(i)));
        }
    });
    bool coherent = true;
    Event event;
    unsigned received = 0U;
    while (received + reader.total_dropped() < messages && reader.wait_pop(event,2000)) {
        const auto expected = static_cast<std::uint8_t>(event.user_code);
        coherent = coherent && event.topic=="Sensor" && event.payload_bytes.size()==240U &&
            std::all_of(event.payload_bytes.begin(),event.payload_bytes.end(),
                        [expected](std::uint8_t byte) {return byte==expected;});
        ++received;
    }
    writer.join();
    check(coherent && received!=0U && received + reader.total_dropped()==messages,
          "inconsistent ring data or lost accounting");
}
} // namespace

int main(int argc, char** argv) try {
    if ((argc==4) && (std::string(argv[1])=="--child")) {
        const auto port = std::stoul(argv[3]);
        check(port>0U && port<=65535U,"invalid port");
        return child(argv[2],static_cast<std::uint16_t>(port));
    }
    check(argc==1,"unexpected arguments");
    const Names names("native_ipc_" + std::to_string(Mutex::current_pid()));
    check(Bus::remove(names.name) && Mutex::remove(names.mutex),"initial cleanup");
    process_test(argv[0],names);
#ifndef _WIN32
    inherited_owner_test(names);
    invalid_state_test(names.name);
#endif
    subscriber_test(names.name);
    check(Bus::remove(names.name) && Mutex::remove(names.mutex) &&
          Bus::remove(names.name) && Mutex::remove(names.mutex),"repeat removal");
    std::cout<<"PASS native IPC: cross-process events, owner death, UDP, filtering, bounds, listener and ring stress\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr<<"FAIL native IPC: "<<e.what()<<'\n';
    return 1;
}
