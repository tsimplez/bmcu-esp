#pragma once
#include <stdint.h>

struct ChannelHardwareConfig;

enum class BufferAdcState : int8_t { invalid = -1, hold, start, stop };
enum class PrinterBufferPhase : uint8_t { inactive, initial, arriving, using_filament, stopped, retract_pending, retracting };
enum class BufferAdcFault : uint8_t { none, invalid_input, timeout };

struct BufferAdcSample {
    int mv = -1;
    uint32_t sampled_at = 0;
    BufferAdcState raw = BufferAdcState::invalid;
    uint32_t changed_at = 0;
    uint32_t stopped_at = 0;
    bool stop_latched = false;

    void update(int value, const ChannelHardwareConfig &config, uint32_t now);
    BufferAdcState state(uint32_t now) const;
};

struct BufferAdcFeed {
    enum class Stage : uint8_t { idle, initial, arriving, ready, following, interlocked };
    Stage stage = Stage::idle;
    PrinterBufferPhase previous = PrinterBufferPhase::inactive;
    BufferAdcFault fault = BufferAdcFault::none;
    uint32_t since = 0;
    bool feeding = false;

    bool armed() const;
    bool run(PrinterBufferPhase phase, BufferAdcState sample, bool permitted, uint32_t now);
};
