#include "NativeTable.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <type_traits>

#if defined(DSS_NATIVE_FAULT_TEST)
#include <cstdlib>
#include <string_view>
#endif

namespace DSS::native {
namespace {
constexpr std::size_t phaseOffset{0U};
constexpr std::size_t freeHead{4U};
constexpr std::size_t freeCount{8U};
constexpr std::size_t signatureOffset{16U};
constexpr std::size_t headerSize{64U};
constexpr std::size_t nextOffset{4U};
constexpr std::uint32_t format{0x44535332U};
constexpr std::uint32_t revision{1U};

struct Signature final {
    std::uint64_t bytes;
    std::uint32_t magic;
    std::uint32_t version;
    std::uint32_t rowSize;
    std::uint32_t pages;
    std::uint32_t buckets;
    std::uint32_t granularity;
};
static_assert(sizeof(Signature) == 32U, "Unexpected segment header layout");

// Test-only builds exercise both sides of the publication point. No hooks
// or environment variable checks are compiled into the normal library.
#if defined(DSS_NATIVE_FAULT_TEST)
thread_local std::array<char, 32U> interruption{};

void interruptAt(const char* const stage)
{
    if (std::string_view{interruption.data()} == stage) {
        std::_Exit(73);
    }
}
#endif
} // namespace

#if defined(DSS_NATIVE_FAULT_TEST)
void Table::setTestInterruption(const char* const stage) noexcept
{
    interruption.fill('\0');
    if (stage != nullptr) {
        const std::string_view name{stage};
        if (name.size() < interruption.size()) {
            static_cast<void>(std::copy(name.begin(), name.end(), interruption.begin()));
        }
    }
}
#endif

void Table::require(const bool valid)
{
    if (!valid) {
        throw std::runtime_error{"DSS: invalid native segment or damaged page chain"};
    }
}

const void* Table::Input::address(const std::size_t offset) const
{
    Table::require(offset < size);
    if (text != nullptr) {
        return &text[offset];
    }
    Table::require(binary != nullptr);
    return &binary[offset];
}

std::uint8_t Table::Input::octet(const std::size_t offset) const
{
    Table::require(offset < size);
    if (text != nullptr) {
        return static_cast<std::uint8_t>(text[offset]);
    }
    Table::require(binary != nullptr);
    return binary[offset];
}

Table::Input Table::view(const Bytes& value) noexcept
{
    return {value.data(), nullptr, value.size()};
}

Table::Input Table::view(const std::string& value) noexcept
{
    return {nullptr, value.data(), value.size()};
}

Table::Input Table::empty() noexcept
{
    return {};
}

void Table::open(const std::string& name, const std::size_t size)
{
    static_assert(std::is_trivially_copyable_v<Row>, "No pointers in row metadata");
    static_assert(sizeof(Row) == 136U, "Unexpected native record layout");
    static_assert(sizeof(Row) + prefix < pageSize, "Head must have data space");
    static_assert(sizeof(std::size_t) >= sizeof(std::uint64_t), "64-bit target required");
    // Reject reuse before changing any dimensions of a live mapping.
    if (mapping_.data() != nullptr) {
        throw std::logic_error{"DSS: table already mapped"};
    }
    if ((size < 4096U) || (size > std::numeric_limits<Id>::max())) {
        throw std::invalid_argument{"DSS: segment size must be between 4096 and UINT32_MAX bytes"};
    }
    // Seven bucket heads for each group of four pages. Index 0 is null.
    buckets_ = static_cast<Id>((size - headerSize) / (4U * pageSize));
    base_ = headerSize + (columns * sizeof(Id) * buckets_);
    pages_ = static_cast<Id>((size - base_) / pageSize);
    const Signature expected{size, format, revision, static_cast<Id>(sizeof(Row)),
                             pages_, buckets_, static_cast<Id>(pageSize)};
    mapping_.open(name, size);
    if (mapping_.created()) {
        // Newly mapped pages are zeroed by the kernel. Publish only after
        // the allocator and all index heads are initialized.
        static_cast<void>(std::memcpy(&mapping_.data()[signatureOffset], &expected, sizeof(expected)));
        rebuild(false);
    } else {
        Signature actual{};
        static_cast<void>(std::memcpy(&actual, &mapping_.data()[signatureOffset], sizeof(actual)));
        require((actual.bytes == expected.bytes) && (actual.magic == expected.magic) &&
                (actual.version == expected.version) && (actual.rowSize == expected.rowSize) &&
                (actual.pages == expected.pages) && (actual.buckets == expected.buckets) &&
                (actual.granularity == expected.granularity));
    }
    ready_ = true;
    recover();
}

std::size_t Table::address(const Id page) const
{
    require((page > 0U) && (page <= pages_));
    return base_ + (static_cast<std::size_t>(page - 1U) * pageSize);
}

std::size_t Table::bucketAddress(const std::size_t column, const Id bucket) const
{
    require((column < columns) && (bucket < buckets_));
    return headerSize + (((column * buckets_) + bucket) * sizeof(Id));
}

Table::Id Table::readId(const std::size_t offset) const
{
    require(offset <= (mapping_.size() - sizeof(Id)));
    Id result{0U};
    static_cast<void>(std::memcpy(&result, &mapping_.data()[offset], sizeof(result)));
    return result;
}

void Table::writeId(const std::size_t offset, const Id value)
{
    require(offset <= (mapping_.size() - sizeof(Id)));
    static_cast<void>(std::memcpy(&mapping_.data()[offset], &value, sizeof(value)));
}

Table::Id Table::nextPage(const Id page) const
{
    return readId(address(page) + nextOffset);
}

Table::State Table::state(const Id page) const
{
    const auto tag = mapping_.data()[address(page)];
    require(tag <= static_cast<std::uint8_t>(State::Retiring));
    return static_cast<State>(tag);
}

void Table::mark(const Id page, const State value)
{
    mapping_.data()[address(page)] = static_cast<std::uint8_t>(value);
}

// All accesses are serialized by the robust domain mutex. The one-byte
// commit marker and fences order stores across process death on x64.
// This protocol concerns volatile shared RAM, not persistence after power loss.
void Table::phase(const Phase value) noexcept
{
    std::atomic_thread_fence(std::memory_order_seq_cst);
    mapping_.data()[phaseOffset] = static_cast<std::uint8_t>(value);
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

Table::Row Table::readRow(const Id page) const
{
    Row result{};
    static_cast<void>(std::memcpy(&result, &mapping_.data()[address(page) + prefix], sizeof(result)));
    require((result.conditionCount <= 4U) && (result.isSchema <= 1U));
    require((result.lengths.at(topicField) > 0U) &&
            (length(result) <= (static_cast<std::size_t>(pages_) * (pageSize - prefix))));
    return result;
}

void Table::writeLinks(const Id page, const Row& row)
{
    // Never rewrite immutable lengths or payload while changing indexes.
    const std::size_t offset{address(page) + prefix + offsetof(Row, links)};
    static_cast<void>(std::memcpy(&mapping_.data()[offset], &row.links, sizeof(row.links)));
}

std::size_t Table::length(const Row& row) noexcept
{
    std::size_t size{sizeof(Row)};
    for (const Id n : row.lengths) {
        size += n;
    }
    return size;
}

std::size_t Table::needed(const std::size_t size) noexcept
{
    constexpr std::size_t capacity{pageSize - prefix};
    return (size + capacity - 1U) / capacity;
}

void Table::recover()
{
    require(ready_);
    const auto value = mapping_.data()[phaseOffset];
    require(value <= static_cast<std::uint8_t>(Phase::Published));
    const auto status = static_cast<Phase>(value);
    if (status != Phase::Clean) {
        rebuild(status == Phase::Published);
    }
}

void Table::claim(const Id page, const Row& row)
{
    const std::size_t count{needed(length(row))};
    require(count <= pages_);
    Id current{page};
    for (std::size_t i{1U}; i < count; ++i) {
        current = nextPage(current);
        require(state(current) == State::Free);
        mark(current, State::Tail);
    }
    require(nextPage(current) == 0U);
}

void Table::rebuild(const bool published)
{
    // Idempotent. A process may itself die while recovering. Only head
    // markers decide ownership. Links, tail tags and free lists are derived.
    for (Id i{1U}; i <= pages_; ++i) {
        const State tag{state(i)};
        const bool retain{(tag == State::Live) || ((tag == State::Adding) && published) ||
                          ((tag == State::Retiring) && (!published))};
        mark(i, retain ? State::Live : State::Free);
    }
    static_cast<void>(std::fill_n(&mapping_.data()[headerSize], base_ - headerSize, std::uint8_t{0U}));
    for (Id i{1U}; i <= pages_; ++i) {
        if (state(i) == State::Live) {
            Row row{readRow(i)};
            claim(i, row);
            row.links = {};
            addIndexes(i, row);
        }
    }
#if defined(DSS_NATIVE_FAULT_TEST)
    interruptAt("rebuild");
#endif
    Id free{0U};
    Id count{0U};
    for (Id i{pages_}; i > 0U; --i) {
        if (state(i) == State::Free) {
            writeId(address(i) + nextOffset, free);
            free = i;
            ++count;
        }
    }
    writeId(freeHead, free);
    writeId(freeCount, count);
    phase(Phase::Clean);
}

Table::Id Table::allocate()
{
    const Id count{readId(freeCount)};
    const Id page{readId(freeHead)};
    require((count > 0U) && (count <= pages_) && (state(page) == State::Free));
    writeId(freeHead, nextPage(page));
    writeId(freeCount, count - 1U);
    mark(page, State::Tail);
    writeId(address(page) + nextOffset, 0U);
    return page;
}

void Table::release(const Id head)
{
    Id current{head};
    Id count{readId(freeCount)};
    Id free{readId(freeHead)};
    while (current != 0U) {
        require((count < pages_) && (state(current) ==
            ((current == head) ? State::Retiring : State::Tail)));
        const Id next{nextPage(current)};
        mark(current, State::Free);
        writeId(address(current) + nextOffset, free);
        free = current;
        current = next;
        ++count;
    }
    writeId(freeHead, free);
    writeId(freeCount, count);
}

std::size_t Table::available()
{
    recover();
    const Id count{readId(freeCount)};
    require(count <= pages_);
    return static_cast<std::size_t>(count) * (pageSize - prefix);
}

Table::Id Table::bucketOf(const Input topic, const Input field) const
{
    // Bounded arithmetic. Exact byte comparison resolves all collisions.
    std::uint64_t hash{5381U};
    for (const auto part : {topic, field}) {
        for (std::size_t i{0U}; i < part.size; ++i) {
            hash = ((hash * 33U) + part.octet(i)) & 0xFFFFFFFFULL;
        }
        hash = ((hash * 33U) + 257U) & 0xFFFFFFFFULL;
    }
    return static_cast<Id>(hash % buckets_);
}

Table::Query Table::query(const std::string& topic, const std::size_t column, const Input value) const
{
    const Input name{view(topic)};
    return {name, value, column, bucketOf(name, value)};
}

bool Table::indexed(const Row& row, const std::size_t column) noexcept
{
    return (row.isSchema != 0U) ? (column == directory) :
           ((column == all) || (column <= row.conditionCount));
}

void Table::addIndexes(const Id page, Row& row)
{
    for (std::size_t i{0U}; i < columns; ++i) {
        if (indexed(row, i)) {
            const auto location{bucketAddress(i, row.buckets.at(i))};
            const Id head{readId(location)};
            if (head != 0U) {
                Row next{readRow(head)};
                next.links.at(i).previous = page;
                writeLinks(head, next);
            }
            row.links.at(i) = Link{0U, head};
            writeId(location, page);
        }
    }
    writeLinks(page, row);
}

void Table::removeIndexes(const Id page, const Row& row)
{
    for (std::size_t i{0U}; i < columns; ++i) {
        if (indexed(row, i)) {
            const Link link{row.links.at(i)};
            if (link.previous == 0U) {
                const auto location{bucketAddress(i, row.buckets.at(i))};
                require(readId(location) == page);
                writeId(location, link.next);
            } else {
                Row before{readRow(link.previous)};
                require(before.links.at(i).next == page);
                before.links.at(i).next = link.next;
                writeLinks(link.previous, before);
            }
            if (link.next != 0U) {
                Row after{readRow(link.next)};
                require(after.links.at(i).previous == page);
                after.links.at(i).previous = link.previous;
                writeLinks(link.next, after);
            }
        }
    }
}

void Table::advance(Cursor& cursor, const std::size_t size) const
{
    std::size_t remaining{size};
    while (remaining > 0U) {
        require((cursor.offset >= prefix) && (cursor.offset <= pageSize));
        if (cursor.offset == pageSize) {
            cursor.page = nextPage(cursor.page);
            require(state(cursor.page) == State::Tail);
            cursor.offset = prefix;
        }
        const auto n{std::min(remaining, pageSize - cursor.offset)};
        cursor.offset += n;
        remaining -= n;
    }
}

void Table::put(Cursor& cursor, const Input input)
{
    std::size_t done{0U};
    while (done < input.size) {
        if (cursor.offset == pageSize) {
            const Id next{allocate()};
            writeId(address(cursor.page) + nextOffset, next);
            cursor = {next, prefix};
#if defined(DSS_NATIVE_FAULT_TEST)
            interruptAt("chain");
#endif
        }
        const auto n{std::min(input.size - done, pageSize - cursor.offset)};
        static_cast<void>(std::memcpy(&mapping_.data()[address(cursor.page) + cursor.offset], input.address(done), n));
        cursor.offset += n;
        done += n;
    }
}

bool Table::equal(Cursor& cursor, const Input input) const
{
    bool same{true};
    std::size_t done{0U};
    while (same && (done < input.size)) {
        if (cursor.offset == pageSize) {
            cursor.page = nextPage(cursor.page);
            require(state(cursor.page) == State::Tail);
            cursor.offset = prefix;
        }
        const auto n{std::min(input.size - done, pageSize - cursor.offset)};
        same = (std::memcmp(&mapping_.data()[address(cursor.page) + cursor.offset], input.address(done), n) == 0);
        cursor.offset += n;
        done += n;
    }
    return same;
}

Bytes Table::body(const Id page, const Row& row) const
{
    Cursor cursor{page, prefix + sizeof(Row)};
    const std::size_t size{row.lengths.at(bodyField)};
    advance(cursor, length(row) - sizeof(Row) - size);
    Bytes result(size);
    std::size_t done{0U};
    while (done < size) {
        if (cursor.offset == pageSize) {
            cursor.page = nextPage(cursor.page);
            require(state(cursor.page) == State::Tail);
            cursor.offset = prefix;
        }
        const auto n{std::min(size - done, pageSize - cursor.offset)};
        static_cast<void>(std::memcpy(&result.at(done), &mapping_.data()[address(cursor.page) + cursor.offset], n));
        cursor.offset += n;
        done += n;
    }
    return result;
}

bool Table::matches(const Id page, const Row& row, const Query& request) const
{
    require((state(page) == State::Live) && indexed(row, request.column) &&
            (row.buckets.at(request.column) == request.bucket));
    Cursor cursor{page, prefix + sizeof(Row)};
    bool same{row.lengths.at(topicField) == request.topic.size};
    if (same) {
        same = equal(cursor, request.topic);
    }
    if (same && (request.column < all)) {
        const auto field{keyField + request.column};
        std::size_t skip{0U};
        for (std::size_t i{keyField}; i < field; ++i) {
            skip += row.lengths.at(i);
        }
        advance(cursor, skip);
        same = row.lengths.at(field) == request.value.size;
        if (same) {
            same = equal(cursor, request.value);
        }
    }
    return same;
}

Table::Id Table::find(const Query& request) const
{
    Id page{readId(bucketAddress(request.column, request.bucket))};
    Id visited{0U};
    while (page != 0U) {
        require(visited < pages_);
        const Row row{readRow(page)};
        if (matches(page, row, request)) {
            break;
        }
        page = row.links.at(request.column).next;
        ++visited;
    }
    return page;
}

Table::Id Table::stage(const Row& row, const Inputs& input)
{
    const Id page{allocate()};
    Cursor cursor{page, prefix + sizeof(Row)};
    static_cast<void>(std::memcpy(&mapping_.data()[address(page) + prefix], &row, sizeof(row)));
    for (const Input field : input) {
        put(cursor, field);
    }
    mark(page, State::Adding);
    return page;
}

void Table::retire(const Id page, const Row& row, const Id previous)
{
    mark(page, State::Retiring);
    writeId(address(page) + prefix + offsetof(Row, retiredNext), previous);
    removeIndexes(page, row);
}

void Table::commit(const Id added, const Id removed)
{
#if defined(DSS_NATIVE_FAULT_TEST)
    interruptAt("before");
#endif
    phase(Phase::Published);
#if defined(DSS_NATIVE_FAULT_TEST)
    interruptAt("after");
#endif
    if (added != 0U) {
        mark(added, State::Live);
    }
    Id pending{removed};
    Id released{0U};
    while (pending != 0U) {
        require(released < pages_);
        const Id next{readId(address(pending) + prefix + offsetof(Row, retiredNext))};
        release(pending);
        pending = next;
        ++released;
    }
    phase(Phase::Clean);
}

bool Table::replace(const Id oldPage, Row& row, const Inputs& input)
{
    for (std::size_t i{0U}; i < columns; ++i) {
        if (input.at(i).size > mapping_.size()) {
            return false;
        }
        row.lengths.at(i) = static_cast<Id>(input.at(i).size);
    }
    const Id count{readId(freeCount)};
    require(count <= pages_);
    if (needed(length(row)) > count) {
        return false;
    }
    for (std::size_t i{0U}; i < columns; ++i) {
        if (indexed(row, i)) {
            row.buckets.at(i) = bucketOf(input.at(topicField), (i < all) ? input.at(keyField + i) : empty());
        }
    }
    phase(Phase::Staging);
    const Id added{stage(row, input)};
    if (oldPage != 0U) {
        retire(oldPage, readRow(oldPage), 0U);
    }
    addIndexes(added, row);
    commit(added, oldPage);
    return true;
}

bool Table::registerSchema(const std::string& topic, const Schema& value)
{
    recover();
    if (topic.empty() || (value.conditions > 4U)) {
        return false;
    }
    const Id existing{find(query(topic, directory, empty()))};
    if (existing != 0U) {
        const Row old{readRow(existing)};
        if (value.hash == 0U) {
            return true;
        }
        if (old.schemaHash != 0U) {
            Cursor cursor{existing, prefix + sizeof(Row)};
            advance(cursor, old.lengths.at(topicField));
            if ((old.schemaHash != value.hash) || (old.schemaKeys != value.keys) ||
                (old.conditionCount != value.conditions) ||
                (old.lengths.at(bodyField) != value.type.size())) {
                return false;
            }
            return equal(cursor, view(value.type));
        }
    }
    Row row{};
    row.isSchema = 1U;
    row.schemaHash = value.hash;
    row.schemaKeys = value.keys;
    row.conditionCount = value.conditions;
    Inputs parts{};
    parts.at(topicField) = view(topic);
    parts.at(bodyField) = view(value.type);
    return replace(existing, row, parts);
}

bool Table::schema(const std::string& topic, Schema& out)
{
    recover();
    const Id page{find(query(topic, directory, empty()))};
    if (page == 0U) {
        return false;
    }
    const Row row{readRow(page)};
    const Bytes name{body(page, row)};
    out.type.assign(name.begin(), name.end());
    out.hash = row.schemaHash;
    out.keys = row.schemaKeys;
    out.conditions = row.conditionCount;
    return row.schemaHash != 0U;
}

bool Table::upsert(const std::string& topic, const Bytes& key, const Conditions& conditions,
                   const std::size_t count, const Bytes& payload)
{
    recover();
    if (topic.empty() || (count > conditions.size()) || payload.empty()) {
        return false;
    }
    const Id descriptor{find(query(topic, directory, empty()))};
    if (descriptor != 0U) {
        const Row registration{readRow(descriptor)};
        if ((registration.schemaHash != 0U) &&
            ((registration.conditionCount != count) || ((registration.schemaKeys > 0U) && key.empty()))) {
            return false;
        }
    }
    Row row{};
    Inputs input{};
    row.conditionCount = static_cast<Id>(count);
    input.at(topicField) = view(topic);
    input.at(keyField) = view(key);
    for (std::size_t i{0U}; i < count; ++i) {
        input.at(keyField + 1U + i) = view(conditions.at(i));
    }
    input.at(bodyField) = view(payload);
    const Id old{find(query(topic, primary, view(key)))};
    return replace(old, row, input);
}

std::size_t Table::select(const std::string& topic, const std::size_t column, const Bytes& value,
                          Results* const many, Bytes* const first)
{
    recover();
    require(column <= all);
    const Query request{query(topic, column, view(value))};
    Id page{readId(bucketAddress(column, request.bucket))};
    Id visited{0U};
    std::size_t count{0U};
    while (page != 0U) {
        require(visited < pages_);
        const Row row{readRow(page)};
        if (matches(page, row, request)) {
            ++count;
            if (first != nullptr) {
                *first = body(page, row);
                break;
            }
            if (many != nullptr) {
                many->push_back(body(page, row));
            }
        }
        page = row.links.at(column).next;
        ++visited;
    }
    return count;
}

std::size_t Table::erase(const std::string& topic, const std::size_t column, const Bytes& value)
{
    recover();
    require(column < all);
    const Query request{query(topic, column, view(value))};
    Id page{readId(bucketAddress(column, request.bucket))};
    Id pending{0U};
    Id visited{0U};
    std::size_t count{0U};
    while (page != 0U) {
        require(visited < pages_);
        const Row row{readRow(page)};
        if (matches(page, row, request)) {
            if (count == 0U) {
                phase(Phase::Staging);
            }
            retire(page, row, pending);
            pending = page;
#if defined(DSS_NATIVE_FAULT_TEST)
            interruptAt("during-erase");
#endif
            ++count;
        }
        page = row.links.at(column).next;
        ++visited;
    }
    if (count > 0U) {
        commit(0U, pending);
    }
    return count;
}

} // namespace DSS::native
