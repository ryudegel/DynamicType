#include "NativeMapping.hpp"

#include <array>
#include <limits>
#include <stdexcept>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace DSS::native {
namespace {

using ObjectName = std::array<char, 256U>;

// The caller supplies an unqualified, generated domain name. In particular
// an embedded NUL must not alias a different domain in the OS namespace.
bool makeName(const std::string& name, ObjectName& result) noexcept
{
    std::size_t next{0U};
#if !defined(_WIN32)
    result.at(next) = '/';
    ++next;
#endif
    bool valid{(!name.empty()) && (name.size() < (result.size() - next))};
    if (valid) {
        for (const char c : name) {
            const bool letter{((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z'))};
            const bool digit{(c >= '0') && (c <= '9')};
            if ((!letter) && (!digit) && (c != '_') && (c != '-')) {
                valid = false;
                break;
            }
            result.at(next) = c;
            ++next;
        }
        result.at(next) = '\0';
    }
    return valid;
}

#if !defined(_WIN32)
// Only the winning O_EXCL creator may resize or unlink on error. The fd
// can be closed as soon as mmap succeeds. The view then owns its lifetime.
class Candidate final {
public:
    explicit Candidate(const ObjectName& name) noexcept
        : name_{name}
    {
        constexpr mode_t ownerOnly{S_IRUSR | S_IWUSR};
        fd_ = ::shm_open(name_.data(), O_CREAT | O_EXCL | O_RDWR, ownerOnly);
        if (fd_ >= 0) {
            created_ = true;
        } else if (errno == EEXIST) {
            fd_ = ::shm_open(name_.data(), O_RDWR, ownerOnly);
        } else {
            // Checked by map() before any descriptor use.
        }
    }

    ~Candidate() noexcept
    {
        if (fd_ >= 0) {
            static_cast<void>(::close(fd_));
        }
        if (created_ && (!published_)) {
            static_cast<void>(::shm_unlink(name_.data()));
        }
    }

    Candidate(const Candidate&) = delete;
    Candidate(Candidate&&) = delete;
    Candidate& operator=(const Candidate&) = delete;
    Candidate& operator=(Candidate&&) = delete;

    [[nodiscard]] bool created() const noexcept { return created_; }

    std::uint8_t* map(const std::size_t bytes)
    {
        if (fd_ < 0) {
            throw std::runtime_error{"DSS: shm_open failed"};
        }
        if (static_cast<std::uintmax_t>(bytes) >
            static_cast<std::uintmax_t>(std::numeric_limits<off_t>::max())) {
            throw std::invalid_argument{"DSS: segment too large for off_t"};
        }
        const auto length = static_cast<off_t>(bytes);
        if (created_) {
            // ftruncate alone creates a sparse object. Reserve tmpfs space
            // before publishing to avoid delayed SIGBUS on an exhausted /dev/shm.
            if (::ftruncate(fd_, length) != 0) {
                throw std::runtime_error{"DSS: ftruncate failed"};
            }
            if (::posix_fallocate(fd_, 0, length) != 0) {
                throw std::runtime_error{"DSS: could not reserve shared memory"};
            }
        }
        struct stat info{};
        if ((::fstat(fd_, &info) != 0) || (info.st_size != length)) {
            throw std::runtime_error{"DSS: shared memory size mismatch or fstat failed"};
        }
        void* const address = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, 0);
        if (address == MAP_FAILED) {
            throw std::runtime_error{"DSS: mmap failed"};
        }
        if (address == nullptr) {
            static_cast<void>(::munmap(address, bytes));
            throw std::runtime_error{"DSS: unusable null mapping"};
        }
        published_ = true;
        return static_cast<std::uint8_t*>(address);
    }

private:
    const ObjectName& name_;
    int fd_{-1};
    bool created_{false};
    bool published_{false};
};
#endif

} // namespace

Mapping::~Mapping() noexcept
{
#if defined(_WIN32)
    if (view_ != nullptr) {
        static_cast<void>(::UnmapViewOfFile(view_));
    }
    if (section_ != nullptr) {
        static_cast<void>(::CloseHandle(section_));
    }
#else
    if (view_ != nullptr) {
        static_cast<void>(::munmap(view_, length_));
    }
#endif
}

void Mapping::open(const std::string& name, const std::size_t bytes)
{
    ObjectName object{};
    if (view_ != nullptr) {
        throw std::logic_error{"DSS: mapping already open"};
    }
    const bool validName = makeName(name, object);
    if ((bytes == 0U) ||
        (bytes > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max())) ||
        (!validName)) {
        throw std::invalid_argument{"DSS: invalid segment name or size"};
    }
#if defined(_WIN32)
    const auto extent = static_cast<std::uint64_t>(bytes);
    const auto high = static_cast<DWORD>(extent >> 32U);
    const auto low = static_cast<DWORD>(extent & UINT64_C(0xFFFFFFFF));
    ::SetLastError(ERROR_SUCCESS);
    HANDLE const section = ::CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                                high, low, object.data());
    const DWORD result = ::GetLastError();
    if (section == nullptr) {
        throw std::runtime_error{"DSS: CreateFileMapping failed"};
    }
    // A request for a smaller view of an existing section can succeed.
    // The store must compare its exact recorded length before accessing rows.
    void* const address = ::MapViewOfFile(section, FILE_MAP_WRITE, 0U, 0U, bytes);
    if (address == nullptr) {
        static_cast<void>(::CloseHandle(section));
        throw std::runtime_error{"DSS: MapViewOfFile failed"};
    }
    section_ = section;
    created_ = (result != ERROR_ALREADY_EXISTS);
    view_ = static_cast<std::uint8_t*>(address);
#else
    Candidate candidate{object};
    view_ = candidate.map(bytes);
    created_ = candidate.created();
#endif
    length_ = bytes;
}

bool Mapping::remove(const std::string& name) noexcept
{
    ObjectName object{};
    bool success = makeName(name, object);
#if defined(_WIN32)
    // Paging-file-backed sections disappear on final handle/view release.
#else
    if (success) {
        success = ((::shm_unlink(object.data()) == 0) || (errno == ENOENT));
    }
#endif
    return success;
}

} // namespace DSS::native
