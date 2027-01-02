#ifndef DSS_TEXT_HPP
#define DSS_TEXT_HPP

#include <string_view>

namespace DSS::text {
// Only schema syntax and file extensions use these classifications. Keep
// octets in user data unchanged, regardless of the process locale.
constexpr bool digit(char c) noexcept
{
    return (c >= '0') && (c <= '9');
}

constexpr bool space(char c) noexcept
{
    return (c == ' ') || (c == '\t') || (c == '\n') ||
           (c == '\r') || (c == '\f') || (c == '\v');
}

inline constexpr std::string_view capitals{"ABCDEFGHIJKLMNOPQRSTUVWXYZ"};
inline constexpr std::string_view letters{"abcdefghijklmnopqrstuvwxyz"};

constexpr bool alphanumeric(char c) noexcept
{
    return digit(c) || (letters.find(c) != std::string_view::npos) ||
           (capitals.find(c) != std::string_view::npos);
}

constexpr char lower(char c) noexcept
{
    const auto index{capitals.find(c)};
    return (index == std::string_view::npos) ? c : letters[index];
}
} // namespace DSS::text

#endif // DSS_TEXT_HPP
