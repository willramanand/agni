#pragma once

#include "daemon.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Agni::daemon_internal {

// --- Little-endian binary serialization helpers ---

void append_u8(std::string& out, uint8_t v);
void append_u32(std::string& out, uint32_t v);
void append_i32(std::string& out, int32_t v);
void append_u64(std::string& out, uint64_t v);
bool append_str(std::string& out, std::string_view s, size_t max_total);

class WireReader {
  public:
    explicit WireReader(std::string_view data) : data_(data) {}

    [[nodiscard]] size_t remaining() const noexcept {
        return data_.size() - pos_;
    }

    bool read_u8(uint8_t& out) {
        if (remaining() < 1) {
            return false;
        }
        out = static_cast<uint8_t>(data_[pos_++]);
        return true;
    }

    bool read_bool(bool& out) {
        uint8_t v = 0;
        if (!read_u8(v) || v > 1) {
            return false;
        }
        out = v != 0;
        return true;
    }

    bool read_u32(uint32_t& out) {
        if (remaining() < 4) {
            return false;
        }
        const auto* p = reinterpret_cast<const unsigned char*>(data_.data() + pos_);
        out = static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8U) |
              (static_cast<uint32_t>(p[2]) << 16U) | (static_cast<uint32_t>(p[3]) << 24U);
        pos_ += 4;
        return true;
    }

    bool read_i32(int32_t& out) {
        uint32_t u = 0;
        if (!read_u32(u)) {
            return false;
        }
        out = static_cast<int32_t>(u);
        return true;
    }

    bool read_u64(uint64_t& out) {
        if (remaining() < 8) {
            return false;
        }
        const auto* p = reinterpret_cast<const unsigned char*>(data_.data() + pos_);
        uint64_t v = 0;
        for (unsigned i = 0; i < 8; ++i) {
            v |= static_cast<uint64_t>(p[i]) << (i * 8U);
        }
        out = v;
        pos_ += 8;
        return true;
    }

    bool read_str(std::string& out) {
        uint32_t len = 0;
        if (!read_u32(len) || len > remaining()) {
            return false;
        }
        out.assign(data_.data() + pos_, len);
        pos_ += len;
        return true;
    }

    [[nodiscard]] bool at_end() const noexcept {
        return pos_ == data_.size();
    }

  private:
    std::string_view data_;
    size_t pos_ = 0;
};

bool valid_msg_type(uint32_t raw);
bool ascii_iequals(std::string_view a, std::string_view b);
bool ascii_istarts_with(std::string_view s, std::string_view prefix);

} // namespace Agni::daemon_internal
