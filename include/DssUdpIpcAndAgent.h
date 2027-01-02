#ifndef DSS_PUBLIC_DSSUDPIPCANDAGENT_H
#define DSS_PUBLIC_DSSUDPIPCANDAGENT_H

#include "DssExport.h"
#include "DssShmDataStore.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

DSS_PUSH_DLL_WARNINGS

namespace DSS {

struct DSS_API UdpIpcFrame {
    std::string topic_name;
    std::vector<uint8_t> pk_bytes;
    std::vector<uint8_t> cdr_payload;

    std::vector<uint8_t> pack_for_udp() const;
    static UdpIpcFrame unpack_from_udp(const uint8_t* buf, size_t size);
};

class DSS_API DssUdpNode {
public:
    explicit DssUdpNode(uint16_t listen_port = 0);
    ~DssUdpNode() noexcept;

    DssUdpNode(const DssUdpNode&) = delete;
    DssUdpNode& operator=(const DssUdpNode&) = delete;

    bool is_bound() const noexcept;
    uint16_t port() const noexcept;

    bool send_cdr_frame(uint16_t target_port, const UdpIpcFrame& frame) const;
    bool receive_cdr_frame(UdpIpcFrame& out_frame) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

class DSS_API DssAgentBroker {
public:
    DssAgentBroker(uint16_t agent_udp_port,
                   DssDomainShmStore& shm_store,
                   const CTypeRegistry& registry);
    ~DssAgentBroker() noexcept;

    DssAgentBroker(const DssAgentBroker&) = delete;
    DssAgentBroker& operator=(const DssAgentBroker&) = delete;

    bool is_active() const noexcept;
    uint16_t udp_port() const noexcept;

    bool process_incoming_udp_and_publish_dds();
    void publish_raw_cdr_to_dds(const std::string& topic_name, const std::vector<uint8_t>& cdr_bytes);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace DSS

DSS_POP_DLL_WARNINGS

#endif // DSS_PUBLIC_DSSUDPIPCANDAGENT_H
