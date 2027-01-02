#ifndef DSS_NATIVE_TABLE_HPP
#define DSS_NATIVE_TABLE_HPP

#include "NativeMapping.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace DSS::native {

using Bytes = std::vector<std::uint8_t>;
using Conditions = std::array<Bytes, 4U>;
using Results = std::vector<Bytes>;

struct Schema final {
    std::string type{};
    std::uint64_t hash{0U};
    std::uint32_t keys{0U};
    std::uint32_t conditions{0U};
};

// The caller holds the domain's robust interprocess mutex throughout each call.
// Only this process-local view has a pointer. The mapped representation uses
// page numbers, explicitly sized integers and byte strings.
class Table final {
public:
    static constexpr std::size_t primary{0U};
    static constexpr std::size_t all{5U};

    // A contiguous lookup of exactly this size may borrow a frame only
    // until the caller drops the domain lock. No mapped pointer is retained.
    struct Frame final {
        std::size_t size{0U};
        const std::uint8_t* data{nullptr};
    };

    // Optional, caller-owned destination for the fixed part of a primary read.
    // A zero length on return means the entire record is in the first buffer.
    struct Prefix final {
        static constexpr std::size_t minimum{4U * 1024U};
        std::size_t length{0U};
        std::array<std::uint8_t, 256U> bytes{};
    };

    // A header is present only when the matching result holds an owned tail.
    struct Split final {
        std::size_t length{0U};
        Results& headers;
        std::size_t minimum{1024U};
        Bytes* prepare(std::size_t index, std::size_t size) const;
    };

    Table() noexcept = default;
    Table(const Table&) = delete;
    Table(Table&&) = delete;
    Table& operator=(const Table&) = delete;
    Table& operator=(Table&&) = delete;
    ~Table() noexcept = default;

#if defined(DSS_NATIVE_FAULT_TEST)
    static void setTestInterruption(const char* stage) noexcept;
#endif
    void open(const std::string& name, std::size_t size);
    bool schema(const std::string& topic, Schema& out);
    bool registerSchema(const std::string& topic, const Schema& value);
    bool upsert(const std::string& topic, const Bytes& key, const Conditions& conditions,
                std::size_t count, const Bytes& payload, const Schema* committed = nullptr);
    bool upsertWords(const std::string& topic, const Bytes& frame, std::size_t keys,
                     const std::array<std::size_t, 4U>& positions, std::size_t count,
                     const Schema* committed);
    // The first returned-count entries of many are valid. Existing entries
    // are reusable buffers, so the vector can remain larger after a shorter read.
    std::size_t select(const std::string& topic, std::size_t column, const Bytes& value,
                       Results* many, Bytes* first, Prefix* prefixOut = nullptr, Split* split = nullptr,
                       Frame* frame = nullptr);
    std::size_t erase(const std::string& topic, std::size_t column, const Bytes& value);
    std::size_t available();

private:
    using Id = std::uint32_t;
    static constexpr std::size_t directory{6U};
    static constexpr std::size_t columns{7U};
    static constexpr std::size_t pageSize{256U};
    static constexpr std::size_t prefix{8U};
    static constexpr std::size_t topicField{0U};
    static constexpr std::size_t keyField{1U};
    static constexpr std::size_t bodyField{6U};

    // Index 0 holds primary keys, 1..4 are non-unique secondary indexes,
    // 5 enumerates all rows of a topic, 6 identifies schema records.
    struct Link final {
        Id previous{0U};
        Id next{0U};
    };
    struct Row final {
        std::uint64_t schemaHash{0U};
        Id schemaKeys{0U};
        Id conditionCount{0U};
        Id isSchema{0U};
        std::array<Id, columns> lengths{};
        std::array<Id, columns> buckets{};
        std::array<Link, columns> links{};
        Id retiredNext{0U};
    };
    // Preserve the type of the underlying storage. Only the copy/comparison
    // functions take void pointers, and there is no cast back from void*.
    struct Input final {
        const std::uint8_t* binary{nullptr};
        const char* text{nullptr};
        std::size_t size{0U};
        const void* address(std::size_t offset) const;
    };
    using Inputs = std::array<Input, columns>;
    struct Cursor final {
        Id page{0U};
        std::size_t offset{0U};
    };
    struct Query final {
        Input topic{};
        Input value{};
        std::size_t column{0U};
        Id bucket{0U};
    };
    enum class State : std::uint8_t { Free, Tail, Live, Adding, Retiring };
    enum class Phase : std::uint8_t { Uninitialized, Clean, Staging, Published };

    // Optional, process-local page numbers for long condition chains.
    // Only page IDs observed under the domain lock, never mapped pointers.
    using Trail = std::array<Id, 12U>;
    std::vector<Trail> trails_{};
    void enableTrails();

    Mapping mapping_{};
    bool ready_{false};
    bool packed_{false};
    Id pages_{0U};
    Id buckets_{0U};
    std::size_t base_{0U};

    static Input view(const Bytes& value) noexcept;
    static Input view(const std::string& value) noexcept;
    static Input empty() noexcept;
    static bool indexed(const Row& row, std::size_t column) noexcept;
    static std::size_t length(const Row& row) noexcept;
    static std::size_t needed(std::size_t size) noexcept;
    static void require(bool valid);
    static Id hashPart(Id seed, Input part);
    Query query(const std::string& topic, std::size_t column, Input value) const;
    std::size_t address(Id page) const;
    std::size_t payload(Id page) const;
    Id span(Id page) const;
    void setSpan(Id page, Id count);
    std::size_t capacity(Id page) const;
    std::size_t bucketAddress(std::size_t column, Id bucket) const;
    Id readId(std::size_t address) const;
    void writeId(std::size_t address, Id value);
    Row readRow(Id page) const;
    void writeLinks(Id page, const Row& row);
    std::size_t linkAddress(Id page, std::size_t column) const;
    Id nextPage(Id page) const;
    State state(Id page) const;
    void mark(Id page, State state);
    void phase(Phase value) noexcept;
    void recover();
    void rebuild(bool published);
    void claim(Id page, const Row& row);
    Id allocate(std::size_t& remaining);
    void release(Id head);
    void addIndexes(Id page, Row& row, Id oldPage = 0U);
    void redirect(Id page, const Row& row, std::size_t column, Id replacement);
    void advance(Cursor& cursor, std::size_t size) const;
    void put(Cursor& cursor, Input input, std::size_t& remaining);
    std::size_t readable(Cursor& cursor) const;
    bool equal(Cursor& cursor, Input input) const;
    void body(Id page, const Row& row, Bytes& out, Prefix* prefixOut = nullptr) const;
    const std::uint8_t* wordBody(Id page, const Row& row, const Query& request,
                                 std::size_t total) const;
    bool matches(Id page, const Row& row, const Query& request) const;
    Id find(const Query& request, Row& found) const;
    Id stage(const Row& row, const Inputs& input);
    bool upsertInputs(const std::string& topic, Inputs& input, std::size_t count, const Schema* committed);
    bool replaceLargeBody(Id page, const Row& row, Input body, Id pages);
    bool updateBody(Id page, const Row& row, const Inputs& input, std::size_t count, Input body);
    bool replace(Id oldPage, Row& row, const Inputs& input);
    void retire(Id page, const Row& row, Id previous);
    void commit(Id added, Id removed);
};

} // namespace DSS::native
#endif
