#pragma once
#include "journal.hpp"
#include <Arduino.h>
#include <Wire.h>

namespace elder {
constexpr uint32_t SecondsPerDay = 86400;
constexpr uint32_t Utc8 = 28800;
constexpr uint32_t EarliestUtc = 1767225600; // 2026-01-01
constexpr uint32_t LatestUtc = 4102444799;  // 2099-12-31

struct DateParts { int year; uint8_t month, day, hour, minute, second; };
bool toEpoch(const DateParts& in, uint32_t& epoch);
DateParts fromEpoch(uint32_t epoch);

class BoardBus {
public:
    explicit BoardBus(TwoWire& wire) : w_(wire) {}
    bool read(uint8_t addr, const uint8_t* prefix, uint8_t count, uint8_t* data, uint8_t n);
    bool write(uint8_t addr, const uint8_t* prefix, uint8_t prefixLen, const uint8_t* data, uint8_t n);
private:
    TwoWire& w_;
};

class Fram final : public BlockDevice {
public:
    explicit Fram(BoardBus& io) : bus_(io) {}
    bool read(uint16_t addr, uint8_t* data, size_t n) override;
    bool write(uint16_t addr, const uint8_t* data, size_t n) override;
private:
    static constexpr size_t StoreSize = 20480u;
    void ensureLoaded();
    bool flushFlash();
    BoardBus& bus_;
    uint8_t buf_[StoreSize]{};
    bool loaded_ = false;
};

class Rtc {
public:
    explicit Rtc(BoardBus& bus) : bus_(bus) {}
    uint32_t read();
    bool set(uint32_t utc);
private:
    BoardBus& bus_;
    uint32_t baseUtc_ = 0;
    uint32_t baseMs_ = 0;
};

class Temperature {
public:
    explicit Temperature(BoardBus& bus) : bus_(bus) {}
    // Non-blocking conversion for on-board AH20-F (AHT20 @ 0x38).
    bool step(uint32_t now, bool enable, int16_t calibration, int16_t& reading, bool& valid);
    bool hasReading() const { return hasValid_; }
    int16_t lastTempTenths() const { return lastTemp_; }
    uint8_t lastHumidityPct() const { return lastHumidity_; }
private:
    BoardBus& bus_;
    uint32_t at_ = 0;
    bool initialized_ = false, converting_ = false, scheduled_ = false, hasValid_ = false;
    int16_t lastTemp_ = 0;
    uint8_t lastHumidity_ = 0;
};

class DoubleTap {
public:
    explicit DoubleTap(BoardBus& bus) : bus_(bus) {}
    bool begin();
    bool step(uint32_t now, bool enabled);
private:
    BoardBus& bus_;
    uint8_t addr_ = 0;
    uint32_t at_ = 0, firstTap_ = 0, lastEdge_ = 0;
    int16_t prev_[3]{};
    bool sampled_ = false, first_ = false, edge_ = false;
};
}
