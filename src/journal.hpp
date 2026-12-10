#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <type_traits>

namespace elder {
class BlockDevice {
public:
    virtual ~BlockDevice() = default;
    virtual bool read(uint16_t addr, uint8_t* data, size_t size) = 0;
    virtual bool write(uint16_t addr, const uint8_t* data, size_t size) = 0;
};

inline uint32_t crcMore(uint32_t crc, const uint8_t* data, size_t n) {
    while (n--) {
        crc ^= *data++;
        for (uint8_t bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ ((crc & 1u) ? 0xEDB88320u : 0u);
    }
    return crc;
}

// Two slots, complete new payload first, commit magic last. Typed payloads contain
// no pointers and their schema can only change with a new tag.
template <class T, uint16_t Base, uint16_t SlotSize, uint32_t Tag>
class Journal {
    static_assert(std::is_trivially_copyable<T>::value, "durable data must not have pointers/virtual state");
    struct Header { uint32_t tag, sequence, crc, size; };
    static_assert(sizeof(T) + sizeof(Header) <= SlotSize, "persistent slot too small");
    static_assert(Base + SlotSize * 2u <= 32768u, "outside 256-kbit FRAM");
public:
    explicit Journal(BlockDevice& bus) : bus_(bus) {}
    bool load(T& out) {
        Header h[2]{};
        if (!bus_.read(Base, reinterpret_cast<uint8_t*>(&h[0]), sizeof(Header)) ||
            !bus_.read(Base + SlotSize, reinterpret_cast<uint8_t*>(&h[1]), sizeof(Header))) {
            slot_ = -1; sequence_ = 0; return false;
        }
        const bool aNewer = static_cast<int32_t>(h[0].sequence - h[1].sequence) >= 0;
        const uint8_t first = aNewer ? 0 : 1;
        for (uint8_t attempt = 0; attempt < 2; ++attempt) {
            const uint8_t i = (first + attempt) & 1;
            if (h[i].tag == Tag && h[i].size == sizeof(T) &&
                bus_.read(addr(i) + sizeof(Header), reinterpret_cast<uint8_t*>(&out), sizeof(T)) &&
                crc(h[i].sequence, out) == h[i].crc) {
                slot_ = i; sequence_ = h[i].sequence; return true;
            }
        }
        slot_ = -1; sequence_ = 0; return false;
    }
    bool save(const T& value) {
        const uint8_t i = slot_ == 0 ? 1 : 0;
        const uint16_t base = addr(i);
        const uint32_t seq = sequence_ + 1;
        Header h{Tag, seq, crc(seq, value), sizeof(T)};
        const uint32_t invalid = 0;
        if (!bus_.write(base, reinterpret_cast<const uint8_t*>(&invalid), 4) ||
            !bus_.write(base + sizeof(Header), reinterpret_cast<const uint8_t*>(&value), sizeof(T)) ||
            !bus_.write(base + 4, reinterpret_cast<const uint8_t*>(&h) + 4, sizeof(Header) - 4) ||
            !bus_.write(base, reinterpret_cast<const uint8_t*>(&h.tag), 4))
            return false;
        slot_ = i; sequence_ = seq; return true;
    }
private:
    static uint16_t addr(uint8_t i) { return static_cast<uint16_t>(Base + i * SlotSize); }
    static uint32_t crc(uint32_t seq, const T& value) {
        return ~crcMore(crcMore(0xFFFFFFFFu, reinterpret_cast<const uint8_t*>(&seq), sizeof(seq)),
                        reinterpret_cast<const uint8_t*>(&value), sizeof(T));
    }
    BlockDevice& bus_;
    int8_t slot_ = -1;
    uint32_t sequence_ = 0;
};
}
