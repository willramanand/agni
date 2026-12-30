#include <expected>
#include <version>

#if !defined(__cpp_lib_expected) || __cpp_lib_expected < 202211L
#error "The host core requires C++23 std::expected with monadic operations."
#endif

#if defined(__cpp_exceptions) || defined(__cpp_rtti)
#error "The host core must disable exceptions and RTTI."
#endif

namespace
{
enum class ReadError
{
    Missing,
    Invalid
};

[[nodiscard]]
auto ReadPositive(int value) noexcept -> std::expected<int, ReadError>
{
    if (value <= 0)
    {
        return std::unexpected{ReadError::Invalid};
    }

    return value;
}

[[nodiscard]]
auto CheckResult(int value) noexcept -> std::expected<void, ReadError>
{
    return ReadPositive(value)
        .and_then(ReadPositive)
        .transform(
            [](int) noexcept
            {
            })
        .transform_error(
            [](ReadError) noexcept
            {
                return ReadError::Missing;
            })
        .or_else(
            [](ReadError error) noexcept -> std::expected<void, ReadError>
            {
                return std::unexpected{error};
            });
}
} // namespace

auto main() -> int
{
    const auto k_Valid = CheckResult(1);
    const auto k_Invalid = CheckResult(0);
    return k_Valid.has_value() && !k_Invalid && k_Invalid.error() == ReadError::Missing ? 0 : 1;
}
