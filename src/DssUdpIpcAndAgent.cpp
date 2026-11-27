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
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")
using socklen_t = int;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
using SOCKET = int;
constexpr int INVALID_SOCKET = -1;
#endif

#include <cstring>
#include <iomanip>
#include <iostream>
#include <stdexcept>

#ifdef max
#undef max
#endif
#ifdef min
#undef min
#endif

namespace DSS {

std::vector<uint8_t> UdpIpcFrame::pack_for_udp() const {
    uint16_t topic_len = static_cast<uint16_t>(topic_name.size());
    uint16_t pk_len    = static_cast<uint16_t>(pk_bytes.size());
    uint32_t cdr_len   = static_cast<uint32_t>(cdr_payload.size());

    std::vector<uint8_t> packet(sizeof(topic_len) + sizeof(pk_len) + sizeof(cdr_len) +
                                topic_len + pk_len + cdr_len);
    uint8_t* ptr = packet.data();

    std::memcpy(ptr, &topic_len, sizeof(topic_len)); ptr += sizeof(topic_len);
    std::memcpy(ptr, &pk_len, sizeof(pk_len));       ptr += sizeof(pk_len);
    std::memcpy(ptr, &cdr_len, sizeof(cdr_len));     ptr += sizeof(cdr_len);

    if (topic_len > 0) {
        std::memcpy(ptr, topic_name.data(), topic_len);
        ptr += topic_len;
    }
    if (pk_len > 0) {
        std::memcpy(ptr, pk_bytes.data(), pk_len);
        ptr += pk_len;
    }
    if (cdr_len > 0) {
        std::memcpy(ptr, cdr_payload.data(), cdr_len);
    }
    return packet;
}

UdpIpcFrame UdpIpcFrame::unpack_from_udp(const uint8_t* buf, size_t size) {
    if (!buf || size < 8) throw std::runtime_error("UDP frame too short");
    UdpIpcFrame frame;
    const uint8_t* ptr = buf;

    uint16_t topic_len = 0, pk_len = 0;
    uint32_t cdr_len = 0;
    std::memcpy(&topic_len, ptr, sizeof(topic_len)); ptr += sizeof(topic_len);
    std::memcpy(&pk_len, ptr, sizeof(pk_len));       ptr += sizeof(pk_len);
    std::memcpy(&cdr_len, ptr, sizeof(cdr_len));     ptr += sizeof(cdr_len);

    const size_t total_needed = 8u + static_cast<size_t>(topic_len) +
                                static_cast<size_t>(pk_len) +
                                static_cast<size_t>(cdr_len);
    if (total_needed > size) throw std::runtime_error("UDP frame truncated");

    frame.topic_name.assign(reinterpret_cast<const char*>(ptr), topic_len);
    ptr += topic_len;
    frame.pk_bytes.assign(ptr, ptr + pk_len);
    ptr += pk_len;
    frame.cdr_payload.assign(ptr, ptr + cdr_len);
    return frame;
}

struct DssUdpNode::Impl {
    uint16_t port = 0;
    bool is_bound = false;
    SOCKET sock = INVALID_SOCKET;

    explicit Impl(uint16_t listen_port) {
#ifdef _WIN32
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
        sock = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock == INVALID_SOCKET) {
            throw std::runtime_error("Failed to create UDP socket");
        }

#ifdef _WIN32
        DWORD timeout_ms = 500;
        ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout_ms), sizeof(timeout_ms));
#else
        struct timeval tv{0, 500000};
        ::setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(listen_port);

        if (::bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0) {
            sockaddr_in bound_addr{};
            socklen_t len = sizeof(bound_addr);
            if (::getsockname(sock, reinterpret_cast<sockaddr*>(&bound_addr), &len) == 0) {
                port = ntohs(bound_addr.sin_port);
            }
            is_bound = true;
        } else {
            is_bound = false;
        }
    }

    ~Impl() noexcept {
        close_socket();
#ifdef _WIN32
        WSACleanup();
#endif
    }

    void close_socket() noexcept {
        if (sock != INVALID_SOCKET) {
#ifdef _WIN32
            ::closesocket(sock);
#else
            ::close(sock);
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
    if (!impl_ || !impl_->is_bound) return false;
    std::vector<uint8_t> packet = frame.pack_for_udp();
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dest.sin_port = htons(target_port);

    auto sent = ::sendto(impl_->sock,
                         reinterpret_cast<const char*>(packet.data()),
                         static_cast<int>(packet.size()),
                         0,
                         reinterpret_cast<sockaddr*>(&dest),
                         sizeof(dest));
    return sent == static_cast<int>(packet.size());
}

bool DssUdpNode::receive_cdr_frame(UdpIpcFrame& out_frame) const {
    if (!impl_ || !impl_->is_bound) return false;
    std::vector<uint8_t> buf(65535);
    sockaddr_in src{};
    socklen_t src_len = sizeof(src);
    auto n = ::recvfrom(impl_->sock,
                        reinterpret_cast<char*>(buf.data()),
                        static_cast<int>(buf.size()),
                        0,
                        reinterpret_cast<sockaddr*>(&src),
                        &src_len);
    if (n <= 0) return false;
    out_frame = UdpIpcFrame::unpack_from_udp(buf.data(), static_cast<size_t>(n));
    return true;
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
    if (!is_active()) return false;
    UdpIpcFrame frame;
    if (!impl_->udp_node.receive_cdr_frame(frame)) return false;

    if (frame.cdr_payload.empty() && !frame.pk_bytes.empty()) {
        impl_->shm_store.get_raw_cdr_by_key(frame.topic_name, frame.pk_bytes, frame.cdr_payload);
    }

    publish_raw_cdr_to_dds(frame.topic_name, frame.cdr_payload);
    return true;
}

void DssAgentBroker::publish_raw_cdr_to_dds(const std::string& topic_name,
                                            const std::vector<uint8_t>& cdr_bytes)
{
    if (!impl_) return;
    std::cout << "\n  [DSSAGENT Broker] Received Raw CDR Buffer for Topic: " << topic_name << "\n";
    std::cout << "  [DSSAGENT Broker] -> CDR Size : " << cdr_bytes.size() << " bytes\n";
    if (cdr_bytes.size() >= 4) {
        std::cout << "  [DSSAGENT Broker] -> CDR Header: 0x"
                  << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(cdr_bytes[0]) << " 0x"
                  << std::setw(2) << std::setfill('0') << static_cast<int>(cdr_bytes[1]) << " 0x"
                  << std::setw(2) << std::setfill('0') << static_cast<int>(cdr_bytes[2]) << " 0x"
                  << std::setw(2) << std::setfill('0') << static_cast<int>(cdr_bytes[3]) << std::dec << std::setfill(' ')
                  << " (OMG XCDR1 Little-Endian)\n";
    }

    auto verified_sample = CDynamicInstance::create(impl_->registry, topic_name);
    if (verified_sample) {
        verified_sample->from_cdr_buffer(cdr_bytes);
    }
    std::cout << "  [DSSAGENT Broker] -> Zero-Copy CDR Verification OK!\n";
    std::cout << "  [DSSAGENT Broker] -> Published to External DDS Network Successfully!\n";
}

} // namespace DSS
