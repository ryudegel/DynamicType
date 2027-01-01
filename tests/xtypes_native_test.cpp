// Opt-in integration example for the Sensor.idl fixture. The storage library
// does not include XTypes headers. Keep all runtime handles in this process.
#include "DssShmDataStore.h"
#include "CShmRobustMutex.h"
#include "Sensor.hpp"
#include "TraditionalDynamicCodec.hpp"
#include <dds/xtypes/frontend/LocalTypeImport.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace xt = dds::xtypes::traditional;
namespace native = dds::xtypes::detail;
namespace frontend = dds::xtypes::frontend;
using Codec = xt::preview_detail::DataCodecAccess;
using Store = DSS::DssDomainShmStore;
using Bytes = std::vector<std::uint8_t>;
using Fields = std::vector<xt::MemberId>;
struct Row {
    Bytes key;
    std::array<Bytes, DSS::MAX_COND_FIELDS> conditions{};
    Bytes body;
};

void require(bool result, const char* message) {
    if (!result) {
        throw std::runtime_error(message);
    }
}

void check(native::Status status, const std::string& operation) {
    if (status != native::Status::Ok) {
        throw std::runtime_error(operation + " status " + std::to_string(static_cast<int>(status)));
    }
}

// Only Sensor's int32 index columns are handled here. No DDS KeyHash is used.
// The field order and byte encoding are shared with the generated C++ type.
class Binding final {
public:
    explicit Binding(const std::filesystem::path& input) {
        const auto file = std::filesystem::canonical(input);
        const auto root = file.parent_path();
        frontend::ScopedIdlImport source(root);
        const auto builder = xt::DynamicTypeBuilderFactory::create_type_w_uri(
            frontend::file_url(file), "Sensor", {frontend::file_url(root)});
        require(bool(builder), "IDL import");
        const auto type = builder->build();
        require(bool(type), "type build");
        for (std::uint32_t i = 0U; i < type->get_member_count(); ++i) {
            xt::DynamicTypeMemberRef member;
            xt::MemberDescriptor descriptor;
            require(type->get_member_by_index(member, i) == xt::RETCODE_OK && member &&
                    member->get_descriptor(descriptor) == xt::RETCODE_OK, "descriptor");
            ids_.emplace(descriptor.name, descriptor.id);
            if (descriptor.is_key) {
                keys_.push_back(descriptor.id);
            }
            for (std::uint32_t j = 0U; j < member->get_annotation_count(); ++j) {
                xt::AnnotationDescriptor annotation;
                require(member->get_annotation(annotation, j) == xt::RETCODE_OK &&
                        annotation.type(), "annotation");
                if (annotation.type()->get_name() == "cond") {
                    indexes_.push_back(descriptor.id);
                }
            }
        }
        require(keys_ == Fields{ids_.at("site_id"), ids_.at("sensor_id")}, "composite key metadata");
        require(indexes_ == Fields{ids_.at("zone"), ids_.at("state")}, "condition metadata");
        sample_ = xt::DynamicDataFactory::create_data(type);
        require(bool(sample_), "create DynamicData");
        const native::BarePrimitiveProfile profile{dds::cdr::Endianness::LITTLE,
            1024U * 1024U, 100000U, dds::cdr::CdrVersion::XCDR1};
        native::DynamicSupportOptions options{profile, profile,
            {100000U, 100000U, 64U, 16U * 1024U * 1024U}, true};
        // This fixture's static codec writes four header bytes and no final padding.
        options.tx_frame = native::SampleFraming::CoreTable39FourOctet;
        options.rx_frame = options.tx_frame;
        auto budget = work();
        check(Codec::bind(sample_, options, budget, support_), "bind");
    }

    void decode(const Bytes& body) {
        auto budget = work();
        check(Codec::deserialize_framed_exact(support_, {body.data(), body.size()},
                                             sample_, budget), "decode");
    }

    void set(const std::string& name, std::int32_t value) {
        require(sample_->set_int32_value(ids_.at(name), value) == xt::RETCODE_OK, "set int32");
    }

    void set_payload(const Bytes& payload) {
        require(sample_->set_byte_values(ids_.at("payload"), payload) == xt::RETCODE_OK,
                "set octet sequence");
    }

    void verify(const Sensor& expected) const {
        Bytes payload;
        require(sample_->get_byte_values(payload, ids_.at("payload")) == xt::RETCODE_OK &&
                payload == expected.payload, "octet sequence");
        require(value(ids_.at("reading")) == expected.reading, "reading");
        const Row row = encode();
        require(row.key == expected.extract_composite_key_bytes(), "key mismatch");
        for (std::size_t i = 0U; i < indexes_.size(); ++i) {
            require(row.conditions.at(i) == expected.extract_cond_slot_bytes(i), "condition mismatch");
        }
        require(row.body == expected.to_cdr_buffer(), "body mismatch");
    }

    Row encode() const {
        Row row{};
        for (const auto id : keys_) {
            DSS::StaticCdr::write_prim(row.key, value(id), 0U);
        }
        for (std::size_t i = 0U; i < indexes_.size(); ++i) {
            DSS::StaticCdr::write_prim(row.conditions.at(i), value(indexes_.at(i)), 0U);
        }
        auto budget = work();
        check(Codec::serialize_framed(support_, sample_, budget, row.body), "encode");
        return row;
    }

private:
    static native::OperationBudget work() {
        return native::OperationBudget({4000000U, 4000000U, 64U, 64U * 1024U * 1024U});
    }
    std::int32_t value(xt::MemberId id) const {
        std::int32_t result = 0;
        require(sample_->get_int32_value(result, id) == xt::RETCODE_OK, "get int32");
        return result;
    }
    std::map<std::string, xt::MemberId> ids_;
    Fields keys_;
    Fields indexes_;
    xt::DynamicDataRef sample_;
    native::DynamicTypeSupport support_;
};

struct Domain final {
    const int id = 200000000 + static_cast<int>(DSS::CShmRobustMutex::current_pid() % 100000000);
    ~Domain() noexcept { static_cast<void>(Store::remove_segment(id)); }
};

void check_store(Binding& binding) {
    const Domain domain{};
    constexpr std::size_t size = 4U * 1024U * 1024U;
    const std::string topic{"SensorXTypes"};
    Store generated(domain.id, size);
    Store dynamic(domain.id, size);
    Sensor sensor{4, 17, 20, 1, -5, Bytes(70001U, 0x81U)};
    sensor.payload.front() = 0x01U;
    sensor.payload.back() = 0xFFU;
    binding.set("site_id", sensor.site_id);
    binding.set("sensor_id", sensor.sensor_id);
    binding.set("zone", sensor.zone);
    binding.set("state", sensor.state);
    binding.set("reading", sensor.reading);
    binding.set_payload(sensor.payload);
    binding.verify(sensor);
    const Row initial = binding.encode();
    require(dynamic.upsert_raw(topic, initial.key, initial.conditions, Sensor::COND_COUNT, initial.body),
            "XTypes insert");
    Sensor snapshot{};
    require(generated.find_by_key_static(topic, sensor, snapshot) &&
            snapshot.to_cdr_buffer() == initial.body, "generated read after XTypes insert");
    sensor.reading = 66;
    sensor.payload.back() = 0xFEU;
    require(generated.upsert_static(topic, sensor) == sensor.to_cdr_buffer(), "static update");
    Bytes bytes;
    require(dynamic.get_raw_cdr_by_key(topic, sensor.extract_composite_key_bytes(), bytes),
            "read from second mapping");
    binding.decode(bytes);
    binding.verify(sensor);

    sensor.zone = 6;
    sensor.state = -1;
    sensor.reading = 107;
    binding.set("zone", sensor.zone);
    binding.set("state", sensor.state);
    binding.set("reading", sensor.reading);
    binding.verify(sensor);
    const Row row = binding.encode();
    require(dynamic.upsert_raw(topic, row.key, row.conditions, Sensor::COND_COUNT, row.body),
            "XTypes update");
    Sensor actual{};
    require(generated.count(topic) == 1U && generated.find_by_key_static(topic, sensor, actual) &&
            actual.to_cdr_buffer() == sensor.to_cdr_buffer(), "generated read after XTypes update");
    std::vector<Sensor> matches;
    require(generated.find_by_cond_static(topic, Sensor::COND_SLOT_zone,
            Sensor::make_cond_key_zone(20), matches) == 0U, "old index retained");
    require(generated.find_by_cond_static(topic, Sensor::COND_SLOT_state,
            Sensor::make_cond_key_state(-1), matches) == 1U &&
            matches.front().to_cdr_buffer() == row.body, "updated index");
    require(dynamic.erase_by_cond_slot(topic, Sensor::COND_SLOT_zone,
            row.conditions.at(Sensor::COND_SLOT_zone)) == 1U && generated.count(topic) == 0U,
            "erase by condition");
}
} // namespace

int main(int argc, char* argv[]) {
    try {
        require(argc == 1 || argc == 2, "usage: xtypes_native_test [Sensor.idl]");
        Binding binding(argc == 2 ? argv[1] : "tests/Sensor.idl");
        check_store(binding);
        std::cout << "PASS  generated Sensor <-> XTypes DynamicData, 70001 octets, "
                     "composite key, condition update/delete\n";
    } catch (const std::exception& e) {
        std::cerr << "xtypes_native_test failed: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
