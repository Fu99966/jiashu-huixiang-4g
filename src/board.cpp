#include "board.hpp"
#include <string.h>
#ifdef ARDUINO_ARCH_STM32
#include <IWatchdog.h>
#endif

namespace elder {
namespace {
bool leap(int y) { return y % 4 == 0 && (y % 100 || y % 400 == 0); }
uint8_t monthDays(int y, uint8_t m) {
    static const uint8_t days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    return days[m - 1] + (m == 2 && leap(y) ? 1 : 0);
}
uint8_t bcd(uint8_t n) { return (n / 10) * 16 + (n % 10); }
bool unbcd(uint8_t reg, uint8_t& result) {
    if ((reg & 15) > 9 || (reg >> 4) > 9) return false;
    result = (reg >> 4) * 10 + (reg & 15);
    return true;
}
bool reached(uint32_t a, uint32_t b) { return static_cast<int32_t>(a - b) >= 0; }
uint8_t sensorCrc(const uint8_t* bytes, uint8_t n) {
    uint8_t crc = 0xff;
    while (n--) {
        crc ^= *bytes++;
        for (uint8_t i = 0; i < 8; ++i)
            crc = static_cast<uint8_t>((crc << 1) ^ ((crc & 0x80) ? 0x31 : 0));
    }
    return crc;
}
}

bool toEpoch(const DateParts& in, uint32_t& epoch) {
    if (in.year < 1970 || in.year > 2099 || !in.month || in.month > 12 || !in.day ||
        in.day > monthDays(in.year, in.month) || in.hour > 23 || in.minute > 59 || in.second > 59)
        return false;
    uint32_t day = 0;
    for (int y = 1970; y < in.year; ++y) day += leap(y) ? 366 : 365;
    for (uint8_t m = 1; m < in.month; ++m) day += monthDays(in.year, m);
    epoch = (day + in.day - 1) * SecondsPerDay + in.hour * 3600u + in.minute * 60u + in.second;
    return true;
}

DateParts fromEpoch(uint32_t epoch) {
    uint32_t days = epoch / SecondsPerDay;
    int y = 1970;
    while (days >= (leap(y) ? 366u : 365u)) days -= leap(y++) ? 366u : 365u;
    uint8_t month = 1;
    while (days >= monthDays(y, month)) days -= monthDays(y, month++);
    const uint32_t sec = epoch % SecondsPerDay;
    return {y, month, static_cast<uint8_t>(days + 1), static_cast<uint8_t>(sec / 3600),
            static_cast<uint8_t>(sec / 60 % 60), static_cast<uint8_t>(sec % 60)};
}

bool BoardBus::read(uint8_t addr, const uint8_t* prefix, uint8_t count, uint8_t* data, uint8_t n) {
    if (count) {
        w_.beginTransmission(addr);
        w_.write(prefix, count);
        if (w_.endTransmission(false) != 0) return false;
    }
    if (w_.requestFrom(addr, n) != n) {
        while (w_.available()) w_.read();
        return false;
    }
    for (uint8_t i = 0; i < n; ++i) data[i] = static_cast<uint8_t>(w_.read());
    return true;
}
bool BoardBus::write(uint8_t addr, const uint8_t* prefix, uint8_t prefixLen, const uint8_t* data, uint8_t n) {
    w_.beginTransmission(addr);
    if (prefixLen) w_.write(prefix, prefixLen);
    if (n) w_.write(data, n);
    return w_.endTransmission() == 0;
}
void Fram::ensureLoaded() {
    if (loaded_) return;
#ifdef ARDUINO_ARCH_STM32
    static constexpr uint32_t FlashBase = 0x08160000u; // STM32F413ZH Sector 15 (128 KiB)
    memcpy(buf_, reinterpret_cast<const void*>(FlashBase), StoreSize);
#else
    memset(buf_, 0xFF, StoreSize);
#endif
    loaded_ = true;
}
bool Fram::flushFlash() {
#ifdef ARDUINO_ARCH_STM32
    static constexpr uint32_t FlashBase = 0x08160000u;
    HAL_FLASH_Unlock();
    FLASH_EraseInitTypeDef erase{};
    erase.TypeErase = FLASH_TYPEERASE_SECTORS;
    erase.VoltageRange = FLASH_VOLTAGE_RANGE_3;
    erase.Sector = FLASH_SECTOR_15;
    erase.NbSectors = 1;
    uint32_t sectorErr = 0;
    IWatchdog.reload();
    bool ok = (HAL_FLASHEx_Erase(&erase, &sectorErr) == HAL_OK);
    IWatchdog.reload();
    if (ok) {
        for (size_t off = 0; off < StoreSize; off += 4) {
            uint32_t word = 0;
            memcpy(&word, buf_ + off, 4);
            if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD, FlashBase + off, word) != HAL_OK) {
                ok = false;
                break;
            }
        }
    }
    HAL_FLASH_Lock();
    IWatchdog.reload();
    return ok;
#else
    return true;
#endif
}
bool Fram::read(uint16_t addr, uint8_t* data, size_t n) {
    if (static_cast<size_t>(addr) + n > StoreSize) return false;
    ensureLoaded();
    memcpy(data, buf_ + addr, n);
    return true;
}
bool Fram::write(uint16_t addr, const uint8_t* data, size_t n) {
    if (static_cast<size_t>(addr) + n > StoreSize) return false;
    ensureLoaded();
    memcpy(buf_ + addr, data, n);
    if (n == 4) {
        uint32_t tag = 0;
        memcpy(&tag, data, 4);
        if ((tag & 0xFFFF0000u) == 0x45430000u) return flushFlash();
    }
    return true;
}
uint32_t Rtc::read() {
    if (!baseUtc_) return 0;
    return baseUtc_ + (millis() - baseMs_) / 1000u;
}
bool Rtc::set(uint32_t utc) {
    if (utc < EarliestUtc || utc > LatestUtc) return false;
    baseUtc_ = utc;
    baseMs_ = millis();
    return true;
}
bool Temperature::step(uint32_t now, bool enable, int16_t calibration, int16_t& reading, bool& valid) {
    if (!enable) { scheduled_ = converting_ = false; return false; }
    if (scheduled_ && !reached(now, at_)) return false;
    scheduled_ = true;
    if (!initialized_) {
        const uint8_t initCmd[] = {0xBE, 0x08, 0x00};
        if (!bus_.write(0x38, initCmd, 3, nullptr, 0)) {
            hasValid_ = false; at_ = now + 10000; valid = false; return true;
        }
        initialized_ = true; at_ = now + 20; return false;
    }
    if (!converting_) {
        const uint8_t trigCmd[] = {0xAC, 0x33, 0x00};
        if (!bus_.write(0x38, trigCmd, 3, nullptr, 0)) {
            initialized_ = false; hasValid_ = false; at_ = now + 10000; valid = false; return true;
        }
        converting_ = true; at_ = now + 90; return false;
    }
    converting_ = false; at_ = now + 10000;
    uint8_t msg[6]{};
    valid = bus_.read(0x38, nullptr, 0, msg, 6) && ((msg[0] & 0x80u) == 0);
    if (valid) {
        const uint32_t rawH = (static_cast<uint32_t>(msg[1]) << 12) |
                              (static_cast<uint32_t>(msg[2]) << 4) |
                              (msg[3] >> 4);
        const uint32_t rawT = (static_cast<uint32_t>(msg[3] & 0x0Fu) << 16) |
                              (static_cast<uint32_t>(msg[4]) << 8) | msg[5];
        const int32_t t10 = static_cast<int32_t>((static_cast<uint64_t>(rawT) * 2000u) >> 20) - 500 + calibration;
        const uint32_t hPct = static_cast<uint32_t>((static_cast<uint64_t>(rawH) * 100u) >> 20);
        reading = static_cast<int16_t>(t10);
        lastTemp_ = reading;
        lastHumidity_ = static_cast<uint8_t>(hPct > 100u ? 100u : hPct);
        hasValid_ = true;
    } else {
        hasValid_ = false;
    }
    return true;
}
bool DoubleTap::begin() {
    const uint8_t who = 0x0f;
    for (uint8_t a : {static_cast<uint8_t>(0x18), static_cast<uint8_t>(0x19)}) {
        uint8_t id = 0;
        if (bus_.read(a, &who, 1, &id, 1) && id == 0x33) {
            const uint8_t r1 = 0x20, r4 = 0x23, c1 = 0x47, c4 = 0x98; // 50Hz, 4g, BDU, high resolution
            if (bus_.write(a, &r1, 1, &c1, 1) && bus_.write(a, &r4, 1, &c4, 1)) {
                addr_ = a; return true;
            }
        }
    }
    return false;
}
bool DoubleTap::step(uint32_t now, bool enabled) {
    if (!enabled) { first_ = edge_ = sampled_ = false; return false; }
    if (!addr_ || !reached(now, at_)) return false;
    at_ = now + 20;
    const uint8_t reg = 0xa8;
    uint8_t b[6]{};
    if (!bus_.read(addr_, &reg, 1, b, 6)) { first_ = edge_ = sampled_ = false; return false; }
    int32_t delta = 0;
    for (uint8_t i = 0; i < 3; ++i) {
        const auto raw = static_cast<int16_t>(static_cast<uint16_t>(b[2*i+1]) << 8 | b[2*i]);
        const int16_t val = raw / 16;
        const int32_t change = static_cast<int32_t>(val) - prev_[i];
        delta += change < 0 ? -change : change;
        prev_[i] = val;
    }
    if (first_ && now - firstTap_ > 500) first_ = false;
    const bool detect = sampled_ && delta > 420 && (!edge_ || now - lastEdge_ >= 100);
    sampled_ = true;
    if (!detect) return false;
    edge_ = true; lastEdge_ = now;
    if (first_ && now - firstTap_ >= 120 && now - firstTap_ <= 500) {
        first_ = false; return true;
    }
    first_ = true; firstTap_ = now;
    return false;
}
}
