#include "NativeTable.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <limits>
#include <new>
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
// Revision 2 separates short runs so a large write need not consume a
// long chain of recently freed single-page rows while a large hole exists.
constexpr std::size_t smallHead{12U};
constexpr std::uint32_t largeRun{64U};
constexpr std::size_t smallRowLimit{4096U};
constexpr std::size_t largeBody{16U * 1024U};
constexpr std::size_t signatureOffset{16U};
constexpr std::size_t headerSize{64U};
constexpr std::uint32_t hashSeed{5381U};
constexpr std::size_t nextOffset{4U};
constexpr std::uint32_t format{0x44535332U};
constexpr std::uint32_t legacyRevision{1U};
constexpr std::uint32_t revision{2U};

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
    packed_ = true;
    if (mapping_.created()) {
        // Newly mapped pages are zeroed by the kernel. Publish only after
        // the allocator and all index heads are initialized.
        static_cast<void>(std::memcpy(&mapping_.data()[signatureOffset], &expected, sizeof(expected)));
        rebuild(false);
    } else {
        Signature actual{};
        static_cast<void>(std::memcpy(&actual, &mapping_.data()[signatureOffset], sizeof(actual)));
        require((actual.bytes == expected.bytes) && (actual.magic == expected.magic) &&
                ((actual.version == expected.version) || (actual.version == legacyRevision)) &&
                (actual.rowSize == expected.rowSize) &&
                (actual.pages == expected.pages) && (actual.buckets == expected.buckets) &&
                (actual.granularity == expected.granularity));
        packed_ = (actual.version == revision);
    }
    ready_ = true;
    recover();
}

std::size_t Table::address(const Id page) const
{
    require((page > 0U) && (page <= pages_));
    return base_ + (static_cast<std::size_t>(page - 1U) * (packed_ ? prefix : pageSize));
}

// Revision 1 interleaves each page header and its data. Revision 2 groups
// headers first, so adjacent pages can be copied as one contiguous extent.
std::size_t Table::payload(const Id page) const
{
    if (!packed_) {
        return address(page) + prefix;
    }
    require((page > 0U) && (page <= pages_));
    return base_ + (static_cast<std::size_t>(pages_) * prefix) +
           (static_cast<std::size_t>(page - 1U) * (pageSize - prefix));
}

// At most 2^32-1 bytes / 256 bytes per page. The unused three bytes between
// the state and next link therefore hold every possible extent length.
Table::Id Table::span(const Id page) const
{
    if (!packed_) {
        return 1U;
    }
    const auto offset{address(page)};
    const auto* const data{mapping_.data()};
    const Id n{static_cast<Id>(data[offset + 1U]) |
               (static_cast<Id>(data[offset + 2U]) << 8U) |
               (static_cast<Id>(data[offset + 3U]) << 16U)};
    require((n > 0U) && (n <= (pages_ - page + 1U)));
    return n;
}

void Table::setSpan(const Id page, const Id count)
{
    const auto offset{address(page)};
    require((count > 0U) && (count <= (pages_ - page + 1U)));
    auto* const data{mapping_.data()};
    data[offset + 1U] = static_cast<std::uint8_t>(count & 255U);
    data[offset + 2U] = static_cast<std::uint8_t>((count >> 8U) & 255U);
    data[offset + 3U] = static_cast<std::uint8_t>((count >> 16U) & 255U);
}

std::size_t Table::capacity(const Id page) const
{
    return static_cast<std::size_t>(span(page)) * (pageSize - prefix);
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
    static_cast<void>(std::memcpy(&result, &mapping_.data()[payload(page)], sizeof(result)));
    require((result.conditionCount <= 4U) && (result.isSchema <= 1U));
    require((result.lengths.at(topicField) > 0U) &&
            (length(result) <= (static_cast<std::size_t>(pages_) * (pageSize - prefix))));
    return result;
}

void Table::writeLinks(const Id page, const Row& row)
{
    // Never rewrite immutable lengths or payload while changing indexes.
    const std::size_t offset{payload(page) + offsetof(Row, links)};
    static_cast<void>(std::memcpy(&mapping_.data()[offset], &row.links, sizeof(row.links)));
}

std::size_t Table::linkAddress(const Id page, const std::size_t column) const
{
    // Array elements are contiguous; require the array itself to contain
    // no extra padding. Change only the affected neighbour's page number.
    static_assert(std::is_standard_layout_v<Row>, "Row must support offsetof");
    static_assert(std::is_standard_layout_v<Link>, "Link must support offsetof");
    static_assert(sizeof(Row::links) == (columns * sizeof(Link)), "Unexpected link array layout");
    require(column < columns);
    return payload(page) + offsetof(Row, links) + (column * sizeof(Link));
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
    std::size_t remaining{needed(length(row))};
    Id current{page};
    while (remaining != 0U) {
        const Id n{span(current)};
        require(n <= remaining);
        // Interior states are derived only during recovery. Reject overlap
        // with any other row head or a previously claimed range.
        for (Id i{(current == page) ? 1U : 0U}; i < n; ++i) {
            require(state(current + i) == State::Free);
            mark(current + i, State::Tail);
        }
        remaining -= n;
        current = nextPage(current);
        require((remaining == 0U) ? (current == 0U) : ((current != 0U) && (current != page)));
    }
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
            writeLinks(i, row);
        }
    }
#if defined(DSS_NATIVE_FAULT_TEST)
    interruptAt("rebuild");
#endif
    Id free{0U};
    Id small{0U};
    Id count{0U};
    for (Id i{pages_}; i > 0U; --i) {
        if (state(i) == State::Free) {
            const Id last{i};
            if (packed_) {
                while ((i > 1U) && (state(i - 1U) == State::Free)) {
                    --i;
                }
                setSpan(i, last - i + 1U);
            }
            const Id n{last - i + 1U};
            Id& list{(packed_ && (n < largeRun)) ? small : free};
            writeId(address(i) + nextOffset, list);
            list = i;
            count += n;
        }
    }
    writeId(freeHead, free);
    writeId(freeCount, count);
    if (packed_) {
        writeId(smallHead, small);
    }
    phase(Phase::Clean);
}

Table::Id Table::allocate(std::size_t& remaining)
{
    const Id count{readId(freeCount)};
    auto list{(packed_ && (remaining < largeRun)) ? smallHead : freeHead};
    Id page{readId(list)};
    // Preserve one-extent small rows when the first recycled hole is short.
    if ((list == smallHead) && (page != 0U) && (remaining > 1U) &&
        (remaining <= needed(smallRowLimit)) && (span(page) < remaining) && (readId(freeHead) != 0U)) {
        list = freeHead;
        page = readId(list);
    }
    if (packed_ && (page == 0U)) {
        list = (list == smallHead) ? freeHead : smallHead;
        page = readId(list);
    }
    require((remaining > 0U) && (remaining <= count) && (count <= pages_) &&
            (state(page) == State::Free));
    const Id n{span(page)};
    require(n <= count);
    const Id take{std::min(n, static_cast<Id>(remaining))};
    writeId(list, nextPage(page));
    if (take != n) {
        const Id rest{page + take};
        // Interior pages are never live heads. After recovery they may
        // still carry a derived Tail tag from their previous owner.
        const State tag{state(rest)};
        require((tag == State::Free) || (tag == State::Tail));
        mark(rest, State::Free);
        setSpan(rest, n - take);
        const auto restList{((n - take) < largeRun) ? smallHead : freeHead};
        writeId(address(rest) + nextOffset, readId(restList));
        writeId(restList, rest);
        setSpan(page, take);
    }
    writeId(freeCount, count - take);
    mark(page, State::Tail);
    writeId(address(page) + nextOffset, 0U);
    remaining -= take;
#if defined(DSS_NATIVE_FAULT_TEST)
    if (take > 1U) {
        interruptAt("chain");
    }
#endif
    return page;
}

void Table::release(const Id head)
{
    Id current{head};
    Id count{readId(freeCount)};
    while (current != 0U) {
        require((count < pages_) && (state(current) ==
            ((current == head) ? State::Retiring : State::Tail)));
        const Id n{span(current)};
        require(n <= (pages_ - count));
        const Id next{nextPage(current)};
        mark(current, State::Free);
        // Only extent heads can own rows. Never touch the payload or
        // iterate over interior pages on the ordinary release path.
        const auto list{(packed_ && (n < largeRun)) ? smallHead : freeHead};
        const Id free{readId(list)};
        if (packed_ && (free != 0U) && ((current + n) == free)) {
            require(state(free) == State::Free);
            const Id merged{n + span(free)};
            writeId(list, nextPage(free));
            setSpan(current, merged);
            const auto dest{(merged < largeRun) ? smallHead : freeHead};
            writeId(address(current) + nextOffset, readId(dest));
            writeId(dest, current);
        } else {
            writeId(address(current) + nextOffset, free);
            writeId(list, current);
        }
        current = next;
        count += n;
#if defined(DSS_NATIVE_FAULT_TEST)
        interruptAt("release");
#endif
    }
    writeId(freeCount, count);
}

std::size_t Table::available()
{
    recover();
    const Id count{readId(freeCount)};
    require(count <= pages_);
    return static_cast<std::size_t>(count) * (pageSize - prefix);
}

Table::Id Table::hashPart(const Id seed, const Input part)
{
    // Include the same delimiter after each part as both stored revisions.
    // Dispatch once per field. Widen the multiply before masking to 32 bits.
    std::uint64_t hash{seed};
    if (part.text != nullptr) {
        for (std::size_t i{0U}; i < part.size; ++i) {
            hash = ((hash * 33U) + static_cast<std::uint8_t>(part.text[i])) & 0xFFFFFFFFULL;
        }
    } else {
        require((part.binary != nullptr) || (part.size == 0U));
        for (std::size_t i{0U}; i < part.size; ++i) {
            hash = ((hash * 33U) + part.binary[i]) & 0xFFFFFFFFULL;
        }
    }
    return static_cast<Id>(((hash * 33U) + 257U) & 0xFFFFFFFFULL);
}

Table::Query Table::query(const std::string& topic, const std::size_t column, const Input value) const
{
    const Input name{view(topic)};
    return {name, value, column, hashPart(hashPart(hashSeed, name), value) % buckets_};
}

bool Table::indexed(const Row& row, const std::size_t column) noexcept
{
    return (row.isSchema != 0U) ? (column == directory) :
           ((column == all) || (column <= row.conditionCount));
}

void Table::addIndexes(const Id page, Row& row, const Id oldPage)
{
    Row old{};
    if (oldPage != 0U) {
        old = readRow(oldPage);
        mark(oldPage, State::Retiring);
        writeId(payload(oldPage) + offsetof(Row, retiredNext), 0U);
    }
    const auto link = [&](const std::size_t i, const bool added, const bool removed) {
        // A bucket chain has no ordering contract. Keep the position for
        // equal buckets, even on a hash collision: matches checks full bytes.
        const bool same{removed && added && (old.buckets.at(i) == row.buckets.at(i))};
        if (removed) {
            redirect(oldPage, old, i, same ? page : 0U);
#if defined(DSS_NATIVE_FAULT_TEST)
            interruptAt("redirect");
#endif
        }
        if (same) {
            row.links.at(i) = old.links.at(i);
        } else if (added) {
            const auto location{bucketAddress(i, row.buckets.at(i))};
            const Id head{readId(location)};
            if (head != 0U) {
                const Row next{readRow(head)};
                require(next.links.at(i).previous == 0U);
                writeId(linkAddress(head, i) + offsetof(Link, previous), page);
            }
            row.links.at(i) = Link{0U, head};
            // Extend learned condition trails on insert. A collision in the
            // local hint table only discards hints, never a live link.
            if (!trails_.empty() && (i > primary) && (i < all) &&
                (row.lengths.at(keyField + i) == sizeof(Id))) {
                auto& trail{trails_.at(row.buckets.at(i) % trails_.size())};
                if ((head != 0U) && (trail.front() == head)) {
                    static_cast<void>(std::memmove(&trail.at(1U), trail.data(),
                                                   (trail.size() - 1U) * sizeof(Id)));
                } else {
                    trail.at(1U) = head;
                    trail.at(2U) = 0U;
                }
                trail.front() = page;
            }
            writeId(location, page);
        }
    };
    if (row.isSchema != 0U) {
        link(directory, true, oldPage != 0U);
    } else {
        // Untyped rows may gain or lose indexes on replacement. Visit both
        // active ranges, but never touch a nonexistent condition column.
        link(primary, true, oldPage != 0U);
        const auto last{(std::max)(row.conditionCount, old.conditionCount)};
        for (std::size_t i{1U}; i <= last; ++i) {
            link(i, i <= row.conditionCount, i <= old.conditionCount);
        }
        link(all, true, oldPage != 0U);
    }
}

void Table::redirect(const Id page, const Row& row, const std::size_t column, const Id replacement)
{
    // Replace one page number or splice out the row when replacement is null.
    // Staging still owns both payloads; recovery derives all links from scratch.
    const Link link{row.links.at(column)};
    const Id forward{(replacement == 0U) ? link.next : replacement};
    if (link.previous == 0U) {
        const auto location{bucketAddress(column, row.buckets.at(column))};
        require(readId(location) == page);
        writeId(location, forward);
    } else {
        const Row before{readRow(link.previous)};
        require(before.links.at(column).next == page);
        writeId(linkAddress(link.previous, column) + offsetof(Link, next), forward);
    }
    if (link.next != 0U) {
        const Row after{readRow(link.next)};
        require(after.links.at(column).previous == page);
        writeId(linkAddress(link.next, column) + offsetof(Link, previous),
                (replacement == 0U) ? link.previous : replacement);
    }
}

std::size_t Table::readable(Cursor& cursor) const
{
    std::size_t limit{capacity(cursor.page)};
    require(cursor.offset <= limit);
    if (cursor.offset == limit) {
        cursor.page = nextPage(cursor.page);
        require(state(cursor.page) == State::Tail);
        cursor.offset = 0U;
        limit = capacity(cursor.page);
    }
    return limit - cursor.offset;
}

void Table::advance(Cursor& cursor, const std::size_t size) const
{
    std::size_t remaining{size};
    while (remaining > 0U) {
        const auto n{std::min(remaining, readable(cursor))};
        cursor.offset += n;
        remaining -= n;
    }
}

void Table::put(Cursor& cursor, const Input input, std::size_t& remaining)
{
    std::size_t done{0U};
    while (done < input.size) {
        std::size_t limit{capacity(cursor.page)};
        require(cursor.offset <= limit);
        if (cursor.offset == limit) {
            const Id next{allocate(remaining)};
            writeId(address(cursor.page) + nextOffset, next);
            cursor = {next, 0U};
            limit = capacity(next);
#if defined(DSS_NATIVE_FAULT_TEST)
            interruptAt("linked");
#endif
        }
        const auto n{std::min(input.size - done, limit - cursor.offset)};
        static_cast<void>(std::memcpy(&mapping_.data()[payload(cursor.page) + cursor.offset], input.address(done), n));
        cursor.offset += n;
        done += n;
    }
}

bool Table::equal(Cursor& cursor, const Input input) const
{
    bool same{true};
    std::size_t done{0U};
    while (same && (done < input.size)) {
        const auto n{std::min(input.size - done, readable(cursor))};
        same = (std::memcmp(&mapping_.data()[payload(cursor.page) + cursor.offset], input.address(done), n) == 0);
        cursor.offset += n;
        done += n;
    }
    return same;
}

void Table::body(const Id page, const Row& row, Bytes& result, Prefix* const prefixOut) const
{
    std::size_t size{row.lengths.at(bodyField)};
    const std::size_t total{length(row)};
    if ((prefixOut != nullptr) &&
        ((size < Prefix::minimum) || (prefixOut->length > prefixOut->bytes.size()) ||
         (prefixOut->length >= size))) {
        prefixOut->length = 0U;
    }
    // Most records fit in one extent. Keep ownership local while avoiding
    // a page walk and the clear/reserve/insert sequence for each lookup.
    if (total <= capacity(page)) {
        const auto* const data{mapping_.data()};
        const auto end{payload(page) + total};
        if ((prefixOut != nullptr) && (prefixOut->length != 0U)) {
            static_cast<void>(std::memcpy(prefixOut->bytes.data(), &data[end - size], prefixOut->length));
            size -= prefixOut->length;
        }
        result.assign(&data[end - size], &data[end]);
        return;
    }
    Cursor cursor{page, sizeof(Row)};
    advance(cursor, total - sizeof(Row) - size);
    // Both parts come from the same locked snapshot, even across extents.
    if (prefixOut != nullptr) {
        std::size_t copied{0U};
        while (copied < prefixOut->length) {
            const auto n{std::min(prefixOut->length - copied, readable(cursor))};
            const auto offset{payload(cursor.page) + cursor.offset};
            static_cast<void>(std::memcpy(&prefixOut->bytes.at(copied), &mapping_.data()[offset], n));
            cursor.offset += n;
            copied += n;
        }
        size -= copied;
    }
    result.clear();
    result.reserve(size);
    while (result.size() < size) {
        const auto n{std::min(size - result.size(), readable(cursor))};
        const auto offset{payload(cursor.page) + cursor.offset};
        const auto* const data{mapping_.data()};
        static_cast<void>(result.insert(result.end(), &data[offset], &data[offset + n]));
        cursor.offset += n;
    }
}

bool Table::matches(const Id page, const Row& row, const Query& request) const
{
    require((state(page) == State::Live) && indexed(row, request.column) &&
            (row.buckets.at(request.column) == request.bucket));
    if (row.lengths.at(topicField) != request.topic.size) {
        return false;
    }
    const bool byValue{request.column < all};
    std::size_t skip{0U};
    if (byValue) {
        const auto field{keyField + request.column};
        if (row.lengths.at(field) != request.value.size) {
            return false;
        }
        for (std::size_t i{keyField}; i < field; ++i) {
            skip += row.lengths.at(i);
        }
    }
    const std::size_t offset{sizeof(Row) + request.topic.size + skip};
    // Metadata lengths were checked by readRow. A colliding bucket still
    // requires byte-for-byte equality for both the topic and indexed value.
    if ((offset + request.value.size) <= capacity(page)) {
        const auto* const data{&mapping_.data()[payload(page)]};
        return (std::memcmp(&data[sizeof(Row)], request.topic.address(0U), request.topic.size) == 0) &&
               ((!byValue) || (request.value.size == 0U) ||
                (std::memcmp(&data[offset], request.value.address(0U), request.value.size) == 0));
    }
    Cursor cursor{page, sizeof(Row)};
    if (!equal(cursor, request.topic)) {
        return false;
    }
    advance(cursor, skip);
    if (byValue) {
        return equal(cursor, request.value);
    }
    return true;
}

Table::Id Table::find(const Query& request, Row& row) const
{
    Id page{readId(bucketAddress(request.column, request.bucket))};
    Id visited{0U};
    while (page != 0U) {
        require(visited < pages_);
        row = readRow(page);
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
    std::size_t remaining{needed(length(row))};
    const Id page{allocate(remaining)};
    const auto start{payload(page)};
    auto* const data{mapping_.data()};
    // Reserve room for Row. Its final links are known only after addIndexes.
    if (remaining == 0U) {
        // The first extent fits the complete, prevalidated row. Each input
        // span contributes exactly the length used for the reservation.
        std::size_t offset{start + sizeof(row)};
        for (const auto& field : input) {
            if (field.size != 0U) {
                static_cast<void>(std::memcpy(&data[offset], field.address(0U), field.size));
                offset += field.size;
            }
        }
    } else {
        Cursor cursor{page, sizeof(Row)};
        for (const auto& field : input) {
            put(cursor, field, remaining);
        }
    }
    require(remaining == 0U);
    return page;
}

void Table::retire(const Id page, const Row& row, const Id previous)
{
    mark(page, State::Retiring);
    writeId(payload(page) + offsetof(Row, retiredNext), previous);
    // Erase only reaches data rows. Directory entries are never erased.
    for (std::size_t i{primary}; i <= row.conditionCount; ++i) {
        redirect(page, row, i, 0U);
    }
    redirect(page, row, all, 0U);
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
        const Id next{readId(payload(pending) + offsetof(Row, retiredNext))};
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
    phase(Phase::Staging);
    // A staged extent remains a tail until the header is complete. Recovery
    // rebuilds indexes from the original heads if any step is interrupted.
    const Id added{stage(row, input)};
    addIndexes(added, row, oldPage);
#if defined(DSS_NATIVE_FAULT_TEST)
    interruptAt("indexed");
#endif
    // Write the new header once with the complete incoming and outgoing links.
    static_cast<void>(std::memcpy(&mapping_.data()[payload(added)], &row, sizeof(row)));
    mark(added, State::Adding);
    commit(added, oldPage);
    return true;
}

bool Table::registerSchema(const std::string& topic, const Schema& value)
{
    recover();
    if (topic.empty() || (value.conditions > 4U)) {
        return false;
    }
    const Query request{query(topic, directory, empty())};
    Row old{};
    const Id existing{find(request, old)};
    if (existing != 0U) {
        if (value.hash == 0U) {
            return true;
        }
        if (old.schemaHash != 0U) {
            Cursor cursor{existing, sizeof(Row)};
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
    row.buckets.at(directory) = request.bucket;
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
    Row row{};
    const Id page{find(query(topic, directory, empty()), row)};
    if (page == 0U) {
        return false;
    }
    Bytes name{};
    body(page, row, name);
    out.type.assign(name.begin(), name.end());
    out.hash = row.schemaHash;
    out.keys = row.schemaKeys;
    out.conditions = row.conditionCount;
    return row.schemaHash != 0U;
}

// Both records occupy one contiguous run. The primary lookup and
// updateBody have compared the topic, key and every condition byte.
bool Table::replaceLargeBody(const Id page, const Row& row, const Input body, const Id pages)
{
    const Id spare{readId(freeHead)};
    if ((spare == 0U) || (span(spare) < pages)) {
        return false;
    }
    require((pages >= largeRun) && (body.binary != nullptr) &&
            (((spare + span(spare)) <= page) || ((page + pages) <= spare)));
    phase(Phase::Staging);
    std::size_t remaining{pages};
    const Id added{allocate(remaining)};
    require((added == spare) && (remaining == 0U));
    auto* const data{mapping_.data()};
    const auto start{payload(page)};
    const auto where{payload(added)};
    const auto header{length(row) - body.size};
    static_cast<void>(std::memcpy(&data[where], &data[start], header));

    // A recycled extent may already contain unchanged blocks. Check every
    // byte we skip. Use a single copy for long streams or dense changes.
    auto* const dest{&data[where + header]};
    constexpr std::size_t block{4096U};
    constexpr std::size_t compareLimit{128U * 1024U};
    bool changed{false};
    for (std::size_t pos{0U}; pos < body.size; pos += block) {
        const auto chunk{std::min(body.size - pos, block)};
        if ((body.size <= compareLimit) && (std::memcmp(&dest[pos], &body.binary[pos], chunk) == 0)) {
            changed = false;
        } else if (changed || (body.size > compareLimit)) {
            static_cast<void>(std::memcpy(&dest[pos], &body.binary[pos], body.size - pos));
            break;
        } else {
            static_cast<void>(std::memcpy(&dest[pos], &body.binary[pos], chunk));
            changed = true;
        }
#if defined(DSS_NATIVE_FAULT_TEST)
        interruptAt("copy");
#endif
    }
    mark(added, State::Adding);
    mark(page, State::Retiring);
    writeId(start + offsetof(Row, retiredNext), 0U);
    for (std::size_t i{primary}; i <= row.conditionCount; ++i) {
        redirect(page, row, i, added);
#if defined(DSS_NATIVE_FAULT_TEST)
        interruptAt("redirect");
#endif
    }
    redirect(page, row, all, added);
    commit(added, page);
    return true;
}

bool Table::updateBody(const Id page, const Row& row, const Inputs& input,
                       const std::size_t count, const Input body)
{
    if ((row.conditionCount != count) || (row.lengths.at(bodyField) != body.size)) {
        return false;
    }
    const auto bytes{length(row)};
    const auto pages{static_cast<Id>(needed(bytes))};
    if (span(page) != pages) {
        return false;
    }
    require(nextPage(page) == 0U);
    auto* const data{mapping_.data()};
    const auto start{payload(page)};
    const auto end{start + bytes - body.size};
    auto offset{start + sizeof(Row) + row.lengths.at(topicField) + row.lengths.at(keyField)};
    for (std::size_t i{0U}; i < count; ++i) {
        const auto value{input.at(keyField + 1U + i)};
        if ((row.lengths.at(keyField + 1U + i) != value.size) ||
            ((value.size != 0U) && (std::memcmp(&data[offset], value.address(0U), value.size) != 0))) {
            return false;
        }
        offset += value.size;
    }
    require(offset == end);
    if (body.size >= largeBody) {
        return replaceLargeBody(page, row, body, pages);
    }
    // Borrow a whole contiguous extent under the domain lock. Neither free
    // list head nor the free count changes. Fail over to copy-on-write if
    // the reserve is fragmented. Large keys also use ordinary replacement.
    if (bytes > smallRowLimit) {
        return false;
    }
    Id shadow{readId(smallHead)};
    if ((shadow == 0U) || (span(shadow) < pages)) {
        shadow = readId(freeHead);
    }
    if (shadow == 0U) {
        return false;
    }
    const Id reserved{span(shadow)};
    if (reserved < pages) {
        return false;
    }
    const Id availablePages{readId(freeCount)};
    require((availablePages <= pages_) && (reserved <= availablePages) &&
            (state(shadow) == State::Free) &&
            (((shadow + reserved) <= page) || ((page + pages) <= shadow)));
    const Id savedNext{nextPage(shadow)};
    const auto shadowStart{payload(shadow)};
    const auto* const source{body.address(0U)};
    // Before Published, recovery retains the live/retiring original. At
    // Published it instead keeps a complete old image while we overwrite.
    // The second Staging transition commits the original with the new body.
    // A P2 process can recover either image with the usual marker rules.
    phase(Phase::Staging);
    static_cast<void>(std::memcpy(&data[shadowStart], &data[start], bytes));
    setSpan(shadow, pages);
    writeId(address(shadow) + nextOffset, 0U);
    mark(shadow, State::Adding);
    mark(page, State::Retiring);
#if defined(DSS_NATIVE_FAULT_TEST)
    interruptAt("undo-prepared");
#endif
    phase(Phase::Published);
#if defined(DSS_NATIVE_FAULT_TEST)
    if (body.size > 1U) {
        static_cast<void>(std::memcpy(&data[end], source, body.size / 2U));
        interruptAt("undo-partial");
    }
#endif
    static_cast<void>(std::memcpy(&data[end], source, body.size));
#if defined(DSS_NATIVE_FAULT_TEST)
    interruptAt("undo-written");
#endif
    phase(Phase::Staging);
#if defined(DSS_NATIVE_FAULT_TEST)
    interruptAt("undo-committed");
#endif
    mark(page, State::Live);
    mark(shadow, State::Free);
#if defined(DSS_NATIVE_FAULT_TEST)
    interruptAt("undo-reclaim");
#endif
    setSpan(shadow, reserved);
    writeId(address(shadow) + nextOffset, savedNext);
    phase(Phase::Clean);
    return true;
}

bool Table::upsert(const std::string& topic, const Bytes& key, const Conditions& conditions,
                   const std::size_t count, const Bytes& payload, const Schema* const committed)
{
    recover();
    if (topic.empty() || (count > conditions.size()) || payload.empty()) {
        return false;
    }
    Inputs input{};
    input.at(keyField) = view(key);
    for (std::size_t i{0U}; i < count; ++i) {
        input.at(keyField + 1U + i) = view(conditions.at(i));
    }
    input.at(bodyField) = view(payload);
    return upsertInputs(topic, input, count, committed);
}

bool Table::upsertWords(const std::string& topic, const Bytes& frame, const std::size_t keys,
                        const std::array<std::size_t, 4U>& positions, const std::size_t count,
                        const Schema* const committed)
{
    // Only the generated/static or validated dynamic codec supplies offsets.
    // All views are borrowed from the immutable CDR until stage() copies them.
    recover();
    constexpr std::size_t header{4U};
    constexpr std::size_t width{sizeof(std::uint32_t)};
    if (topic.empty() || (count > positions.size()) || (frame.size() < header) || (keys == 0U)) {
        return false;
    }
    const auto words{(frame.size() - header) / width};
    if (keys > words) {
        return false;
    }
    Inputs input{};
    input.at(keyField) = Input{&frame.at(header), nullptr, keys * width};
    for (std::size_t i{0U}; i < count; ++i) {
        const auto word{positions.at(i)};
        if (word >= words) {
            return false;
        }
        input.at(keyField + 1U + i) = Input{&frame.at(header + (word * width)), nullptr, width};
    }
    input.at(bodyField) = view(frame);
    return upsertInputs(topic, input, count, committed);
}

bool Table::upsertInputs(const std::string& topic, Inputs& input, const std::size_t count,
                         const Schema* const committed)
{
    const auto& key{input.at(keyField)};
    const auto& body{input.at(bodyField)};
    // Schema and topic enumeration use the same empty field in distinct
    // columns. Reuse the directory and primary bucket numbers on publication.
    const auto name{view(topic)};
    const Id topicHash{hashPart(hashSeed, name)};
    const Id topicBucket{hashPart(topicHash, empty()) % buckets_};
    // A nonzero registration cannot be replaced or removed. Only the
    // domain-locked store passes its committed schema for this exact topic.
    Row found{};
    if ((committed != nullptr) && (committed->hash != 0U)) {
        if ((committed->conditions != count) || ((committed->keys == 0U) != (key.size == 0U))) {
            return false;
        }
    } else {
        const Id descriptor{find({name, empty(), directory, topicBucket}, found)};
        if ((descriptor != 0U) && (found.schemaHash != 0U) &&
            ((found.conditionCount != count) || ((found.schemaKeys == 0U) != (key.size == 0U)))) {
            return false;
        }
    }
    const Id primaryBucket{hashPart(topicHash, key) % buckets_};
    const Id old{find({name, key, primary, primaryBucket}, found)};
    if ((old != 0U) && packed_ && ((body.size <= 2048U) || (body.size >= largeBody))) {
        if (updateBody(old, found, input, count, body)) {
            return true;
        }
    }
    Row row{};
    row.conditionCount = static_cast<Id>(count);
    input.at(topicField) = name;
    row.buckets.at(all) = topicBucket;
    row.buckets.at(primary) = primaryBucket;
    for (std::size_t i{0U}; i < count; ++i) {
        const auto condition{input.at(keyField + 1U + i)};
        if (condition.size > mapping_.size()) {
            return false;
        }
        row.buckets.at(1U + i) = hashPart(topicHash, condition) % buckets_;
    }
    return replace(old, row, input);
}

void Table::enableTrails()
{
    // Allocate the bounded page directory only after a long collision chain.
    constexpr std::size_t limit{10U * 1024U};
    constexpr std::size_t width{Trail{}.size()};
    const std::size_t slots{(buckets_ + width - 1U) / width};
    try {
        trails_.resize(std::min(slots, limit));
    } catch (const std::bad_alloc&) {
        // Remembering candidate pages is optional.
    }
}

// Only called on a validated, single-extent row and a four-byte condition.
// The pointer is consumed before select returns, under the same domain lock.
const std::uint8_t* Table::wordBody(const Id page, const Row& row, const Query& request,
                                    const std::size_t total) const
{
    require((state(page) == State::Live) && indexed(row, request.column) &&
            (row.buckets.at(request.column) == request.bucket));
    const auto field{keyField + request.column};
    if ((row.lengths.at(topicField) != request.topic.size) ||
        (row.lengths.at(field) != sizeof(Id))) {
        return nullptr;
    }
    auto offset{sizeof(Row) + request.topic.size};
    for (std::size_t i{keyField}; i < field; ++i) {
        offset += row.lengths.at(i);
    }
    // Reject colliding values before comparing the full topic.
    const auto* const data{&mapping_.data()[payload(page)]};
    if ((std::memcmp(&data[offset], request.value.binary, sizeof(Id)) != 0) ||
        (std::memcmp(&data[sizeof(Row)], request.topic.text, request.topic.size) != 0)) {
        return nullptr;
    }
    return &data[total - row.lengths.at(bodyField)];
}

Bytes* Table::Split::prepare(const std::size_t index, const std::size_t size) const
{
    constexpr std::size_t maxPrefix{256U};
    constexpr std::size_t maxHeaders{256U};
    if (index >= maxHeaders) {
        return nullptr;
    }
    if ((size >= minimum) && (length < size) && (length > 0U) && (length <= maxPrefix)) {
        if (index >= headers.size()) {
            headers.resize(index + 1U);
        }
        return &headers.at(index);
    }
    if (index < headers.size()) {
        // Never pair a whole frame with an earlier header.
        headers.at(index).clear();
    }
    return nullptr;
}

std::size_t Table::select(const std::string& topic, const std::size_t column, const Bytes& value,
                          Results* const many, Bytes* const first, Prefix* const prefixOut, Split* const split,
                          Frame* const frame)
{
    if (frame != nullptr) {
        frame->data = nullptr;
    }
    recover();
    require(column <= all);
    const Query request{query(topic, column, view(value))};
    const bool wordCondition{(many != nullptr) && (first == nullptr) &&
                             (column > primary) && (column < all) && (value.size() == sizeof(Id))};
    Id page{readId(bucketAddress(column, request.bucket))};
    Trail links{};
    std::size_t queued{0U};
    Trail* trail{nullptr};
    if (wordCondition && (page != 0U) && !trails_.empty()) {
        trail = &trails_.at(request.bucket % trails_.size());
        if (trail->front() == page) {
            // Batch current links under this lock. A remembered page may
            // have been freed, so only consume a link after reaching that
            // exact page through the current chain and validating its row.
            for (const Id candidate : *trail) {
                if ((candidate == 0U) || (candidate > pages_)) {
                    break;
                }
                links.at(queued) = readId(linkAddress(candidate, column) + offsetof(Link, next));
                ++queued;
            }
        }
    }
    Id visited{0U};
    std::size_t count{0U};
    while (page != 0U) {
        require(visited < pages_);
        if ((trail != nullptr) && (visited < trail->size())) {
            if ((visited < queued) && (trail->at(visited) != page)) {
                queued = 0U;
            }
            trail->at(visited) = page;
        }
        const Row row{readRow(page)};
        const std::uint8_t* source{nullptr};
        bool matched{false};
        if (wordCondition && (length(row) <= capacity(page))) {
            source = wordBody(page, row, request, length(row));
            matched = (source != nullptr);
        } else {
            matched = matches(page, row, request);
        }
        if (matched) {
            ++count;
            if (first != nullptr) {
                if ((frame != nullptr) && (frame->size == row.lengths.at(bodyField)) &&
                    (frame->size != 0U) && (length(row) <= capacity(page))) {
                    frame->data = &mapping_.data()[payload(page) + length(row) - frame->size];
                } else {
                    body(page, row, *first, prefixOut);
                }
                break;
            }
            if (many != nullptr) {
                if (count > many->size()) {
                    static_cast<void>(many->emplace_back());
                }
                auto& out{many->at(count - 1U)};
                std::size_t size{row.lengths.at(bodyField)};
                // Short frames need attention only if a previous split left a header here.
                Bytes* header{nullptr};
                if ((split != nullptr) && ((size >= split->minimum) || (count <= split->headers.size()))) {
                    header = split->prepare(count - 1U, wordCondition ? size : 0U);
                }
                if ((header != nullptr) && (split != nullptr)) {
                    if (source == nullptr) {
                        // Read both parts through the same cursor, even if the header spans extents.
                        Prefix head{};
                        head.length = split->length;
                        body(page, row, out, &head);
                        header->assign(head.bytes.data(), head.bytes.data() + head.length);
                    } else {
                        header->assign(source, &source[split->length]);
                        source = &source[split->length];
                        size -= split->length;
                    }
                }
                if (source != nullptr) {
                    if ((size != 0U) && (size == out.size())) {
                        static_cast<void>(std::memcpy(out.data(), source, size));
                    } else {
                        out.assign(source, &source[size]);
                    }
                } else if (header == nullptr) {
                    body(page, row, out);
                }
            }
        }
        page = (visited < queued) ? links.at(visited) : row.links.at(column).next;
        ++visited;
    }
    if (trail != nullptr) {
        if (visited < trail->size()) {
            trail->at(visited) = 0U;
        }
    } else if (wordCondition && (visited > 4U) && (visited > count)) {
        enableTrails();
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
