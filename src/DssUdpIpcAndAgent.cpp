#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include "DssUdpIpcAndAgent.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using DssSockLen = int;
using DssPacketLen = int;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using SOCKET = int;
using DssSockLen = socklen_t;
using DssPacketLen = std::size_t;
constexpr int INVALID_SOCKET = -1;
#endif

#include <array>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <stdexcept>

namespace DSS {
namespace {
// UDP length includes the eight-byte UDP header. IPv4 needs at least 20 bytes.
constexpr std::size_t max_datagram = 65535U - 20U - 8U;
constexpr std::size_t key_size_offset{sizeof(uint16_t)};
constexpr std::size_t cdr_size_offset{key_size_offset + sizeof(uint16_t)};
constexpr std::size_t frame_header{cdr_size_offset + sizeof(uint32_t)};

// Both supported socket ABIs use a 16-byte sockaddr for IPv4.
static_assert(sizeof(sockaddr) == sizeof(sockaddr_in), "Unsupported IPv4 address layout");
sockaddr socket_address(const sockaddr_in& ipv4) noexcept {
    sockaddr address{};
    static_cast<void>(std::memcpy(&address, &ipv4, sizeof(address)));
    return address;
}

bool fits_datagram(const UdpIpcFrame& frame) noexcept {
    constexpr std::size_t budget = max_datagram - frame_header;
    const auto topic = frame.topic_name.size();
    const auto key = frame.pk_bytes.size();
    return (topic <= budget) && (key <= (budget - topic)) &&
           (frame.cdr_payload.size() <= ((budget - topic) - key));
}
// Windows uses char buffers and the public API uses uint8_t. Both
// representations share one length-checked codec without pointer casts.
template<typename Octet>
std::vector<Octet> encode(const UdpIpcFrame& frame) {
    static_assert(sizeof(Octet) == 1U);
    if (!fits_datagram(frame)) {
        throw std::length_error("UDP frame exceeds IPv4 datagram capacity");
    }
    const uint16_t topic_len = static_cast<uint16_t>(frame.topic_name.size());
    const uint16_t pk_len    = static_cast<uint16_t>(frame.pk_bytes.size());
    const uint32_t cdr_len   = static_cast<uint32_t>(frame.cdr_payload.size());

    const std::size_t key_offset{frame_header + topic_len};
    const std::size_t body_offset{key_offset + pk_len};
    std::vector<Octet> packet(body_offset + cdr_len);
    static_cast<void>(std::memcpy(packet.data(), &topic_len, sizeof(topic_len)));
    static_cast<void>(std::memcpy(&packet.at(key_size_offset), &pk_len, sizeof(pk_len)));
    static_cast<void>(std::memcpy(&packet.at(cdr_size_offset), &cdr_len, sizeof(cdr_len)));
    if (topic_len > 0U) {
        static_cast<void>(std::memcpy(&packet.at(frame_header), frame.topic_name.data(), topic_len));
    }
    if (pk_len > 0U) {
        static_cast<void>(std::memcpy(&packet.at(key_offset), frame.pk_bytes.data(), pk_len));
    }
    if (cdr_len > 0U) {
        static_cast<void>(std::memcpy(&packet.at(body_offset), frame.cdr_payload.data(), cdr_len));
    }
    return packet;
}

template<typename Octet>
UdpIpcFrame decode(const Octet* buf, size_t size) {
    static_assert(sizeof(Octet) == 1U);
    if ((buf == nullptr) || (size < frame_header) || (size > max_datagram)) {
        throw std::runtime_error("Invalid UDP datagram size");
    }
    UdpIpcFrame frame;
    uint16_t topic_len{0U};
    uint16_t pk_len{0U};
    uint32_t cdr_len{0U};
    static_cast<void>(std::memcpy(&topic_len, buf, sizeof(topic_len)));
    static_cast<void>(std::memcpy(&pk_len, &buf[key_size_offset], sizeof(pk_len)));
    static_cast<void>(std::memcpy(&cdr_len, &buf[cdr_size_offset], sizeof(cdr_len)));

    const auto remaining = size - frame_header;
    const auto prefix = static_cast<std::size_t>(topic_len) + static_cast<std::size_t>(pk_len);
    if ((prefix > remaining) || (cdr_len != (remaining - prefix))) {
        throw std::runtime_error("UDP frame length mismatch");
    }

    // Compute field offsets only after validating the entire packet.
    const std::size_t key_offset{frame_header + topic_len};
    const std::size_t body_offset{key_offset + pk_len};
    if (topic_len > 0U) {
        frame.topic_name.resize(topic_len);
        static_cast<void>(std::memcpy(frame.topic_name.data(), &buf[frame_header], topic_len));
    }
    if (pk_len > 0U) {
        frame.pk_bytes.resize(pk_len);
        static_cast<void>(std::memcpy(frame.pk_bytes.data(), &buf[key_offset], pk_len));
    }
    if (cdr_len > 0U) {
        frame.cdr_payload.resize(cdr_len);
        static_cast<void>(std::memcpy(frame.cdr_payload.data(), &buf[body_offset], cdr_len));
    }
    return frame;
}

} // namespace

std::vector<uint8_t> UdpIpcFrame::pack_for_udp() const {
    return encode<uint8_t>(*this);
}

UdpIpcFrame UdpIpcFrame::unpack_from_udp(const uint8_t* buf, size_t size) {
    return decode(buf, size);
}

struct DssUdpNode::Impl {
    uint16_t port = 0;
    bool is_bound = false;
    SOCKET sock = INVALID_SOCKET;

    explicit Impl(uint16_t listen_port) {
#ifdef _WIN32
        WSADATA wsa{};
        if (::WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            throw std::runtime_error("Failed to start Winsock");
        }
#endif
        sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock == INVALID_SOCKET) {
#ifdef _WIN32
            static_cast<void>(::WSACleanup());
#endif
            throw std::runtime_error("Failed to create UDP socket");
        }

#ifdef _WIN32
        constexpr DWORD timeout_ms{500U};
        std::array<char, sizeof(timeout_ms)> timeout{};
        static_cast<void>(std::memcpy(timeout.data(), &timeout_ms, sizeof(timeout_ms)));
        const int timeout_result = ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO,
                                               timeout.data(), static_cast<int>(sizeof(timeout_ms)));
#else
        struct timeval tv{0, 500000};
        const int timeout_result = ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif

        if (timeout_result != 0) {
            close_socket();
            return;
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(listen_port);

        const sockaddr local{socket_address(addr)};
        if (::bind(sock, &local, static_cast<DssSockLen>(sizeof(local))) == 0) {
            sockaddr bound{};
            DssSockLen len{static_cast<DssSockLen>(sizeof(bound))};
            if ((::getsockname(sock, &bound, &len) == 0) &&
                (len == static_cast<DssSockLen>(sizeof(bound))) && (bound.sa_family == AF_INET)) {
                sockaddr_in bound_addr{};
                static_cast<void>(std::memcpy(&bound_addr, &bound, sizeof(bound)));
                port = ntohs(bound_addr.sin_port);
                is_bound = (port != 0U);
            }
        }
        if (!is_bound) {
            close_socket();
        }
    }

    ~Impl() noexcept {
        close_socket();
#ifdef _WIN32
        static_cast<void>(::WSACleanup());
#endif
    }

    void close_socket() noexcept {
        if (sock != INVALID_SOCKET) {
#ifdef _WIN32
            static_cast<void>(::closesocket(sock));
#else
            static_cast<void>(::close(sock));
#endif
            sock = INVALID_SOCKET;
        }
    }
};

DssUdpNode::DssUdpNode(uint16_t listen_port)
    : impl_(std::make_unique<Impl>(listen_port)) {}

DssUdpNode::~DssUdpNode() noexcept = default;
bool DssUdpNode::is_bound() const noexcept { return impl_ && impl_->is_bound; }
uint16_t DssUdpNode::port() const noexcept { return impl_ ? impl_->port : 0; }

bool DssUdpNode::send_cdr_frame(uint16_t target_port, const UdpIpcFrame& frame) const {
    if (!impl_ || !impl_->is_bound || (target_port == 0U) || !fits_datagram(frame)) {
        return false;
    }
    const auto packet = encode<char>(frame);
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dest.sin_port = htons(target_port);

    const sockaddr address{socket_address(dest)};
    const auto sent = ::sendto(impl_->sock, packet.data(),
                               static_cast<DssPacketLen>(packet.size()), 0, &address, static_cast<DssSockLen>(sizeof(address)));
    return (sent >= 0) && (static_cast<std::size_t>(sent) == packet.size());
}

bool DssUdpNode::receive_cdr_frame(UdpIpcFrame& out_frame) const {
    if (!impl_ || !impl_->is_bound) {
        return false;
    }
    std::vector<char> buf(max_datagram);
    const auto n = ::recvfrom(impl_->sock, buf.data(),
                              static_cast<DssPacketLen>(buf.size()), 0, nullptr, nullptr);
    if (n <= 0) {
        return false;
    }
    try {
        out_frame = decode(buf.data(), static_cast<std::size_t>(n));
        return true;
    } catch (const std::runtime_error&) {
        return false;
    }
}

struct DssAgentBroker::Impl {
    DssUdpNode udp_node;
    DssDomainShmStore& shm_store;
    const CTypeRegistry& registry;

    Impl(uint16_t agent_udp_port, DssDomainShmStore& store, const CTypeRegistry& reg)
        : udp_node(agent_udp_port), shm_store(store), registry(reg) {}
};

DssAgentBroker::DssAgentBroker(uint16_t agent_udp_port,
                               DssDomainShmStore& shm_store,
                               const CTypeRegistry& registry)
    : impl_(std::make_unique<Impl>(agent_udp_port, shm_store, registry)) {}

DssAgentBroker::~DssAgentBroker() noexcept = default;
bool DssAgentBroker::is_active() const noexcept { return impl_ && impl_->udp_node.is_bound(); }
uint16_t DssAgentBroker::udp_port() const noexcept { return impl_ ? impl_->udp_node.port() : 0; }

bool DssAgentBroker::process_incoming_udp_and_publish_dds() {
    if (!is_active()) {
        return false;
    }
    UdpIpcFrame frame;
    if (!impl_->udp_node.receive_cdr_frame(frame)) {
        return false;
    }

    if (frame.cdr_payload.empty()) {
        if (frame.pk_bytes.empty()) {
            return false;
        }
        const bool found = impl_->shm_store.get_raw_cdr_by_key(
            frame.topic_name, frame.pk_bytes, frame.cdr_payload);
        if (!found || frame.cdr_payload.empty()) {
            return false;
        }
    }

    publish_raw_cdr_to_dds(frame.topic_name, frame.cdr_payload);
    return true;
}

void DssAgentBroker::publish_raw_cdr_to_dds(const std::string& topic_name,
                                            const std::vector<uint8_t>& cdr_bytes)
{
    if (!impl_) {
        return;
    }
    std::cout << "\n  [DSSAGENT Broker] Received Raw CDR Buffer for Topic: " << topic_name << "\n";
    std::cout << "  [DSSAGENT Broker] -> CDR Size : " << cdr_bytes.size() << " bytes\n";
    if (cdr_bytes.size() >= 4) {
        std::cout << "  [DSSAGENT Broker] -> CDR Header: 0x"
                  << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(cdr_bytes[0]) << " 0x"
                  << std::setw(2) << std::setfill('0') << static_cast<int>(cdr_bytes[1]) << " 0x"
                  << std::setw(2) << std::setfill('0') << static_cast<int>(cdr_bytes[2]) << " 0x"
                  << std::setw(2) << std::setfill('0') << static_cast<int>(cdr_bytes[3]) << std::dec << std::setfill(' ')
                  << "\n";
    }

    std::string type{};
    std::uint64_t schema_hash{0U};
    if (!impl_->shm_store.get_registered_topic_schema(topic_name, type, schema_hash)) {
        type = topic_name;
    }
    const auto sample = CDynamicInstance::create(impl_->registry, type);
    bool decoded{false};
    if (sample) {
        decoded = sample->from_cdr_buffer(cdr_bytes);
    }
    std::cout << "  [DSSAGENT demo] local CDR decode "
              << (decoded ? "succeeded" : "failed")
              << ". No DDS writer is connected.\n";
}

} // namespace DSS
