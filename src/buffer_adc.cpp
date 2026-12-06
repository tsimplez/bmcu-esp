#include "buffer_adc.h"
#include "io_config.h"

namespace {
constexpr uint32_t SAMPLE_MAX_AGE_MS = 100;
constexpr uint32_t START_DEBOUNCE_MS = 15;
constexpr uint32_t STOP_HOLD_MS = 300;
constexpr uint32_t INITIAL_CAP_MS = 60000;
constexpr uint32_t BUFFER_FEED_CAP_MS = 30000;
}

/**
 * 分类一次滤波后的缓冲电压并锁存停止位
 * @param value ADC 毫伏值，非正值或超出范围视为不可用
 * @param config 开始和停止窗口
 * @param now 当前毫秒时间
 * 窗口之外保持之前的送料决定；无法从等同空闲电压的断线中可靠区分，运动层仍有限时保护
 */
void BufferAdcSample::update(const int value, const ChannelHardwareConfig &config, const uint32_t now) {
    const auto next = value <= 0 || value > MAX_BUFFER_ADC_MV ? BufferAdcState::invalid :
        value >= config.stop_lo_mv && value <= config.stop_hi_mv ? BufferAdcState::stop :
        value >= config.start_lo_mv && value <= config.start_hi_mv ? BufferAdcState::start : BufferAdcState::hold;
    if (next != raw || now - sampled_at > SAMPLE_MAX_AGE_MS) changed_at = now;
    sampled_at = now;
    mv = value;
    raw = next;
    if (next == BufferAdcState::stop) {
        stopped_at = now;
        stop_latched = true;
    } else if (next == BufferAdcState::invalid || (stop_latched && now - stopped_at >= STOP_HOLD_MS)) {
        stop_latched = false;
    }
}

/**
 * 读取最近一次有效的缓冲档位
 * @param now 当前毫秒时间
 * @return 防抖后的开始位、保持位、锁存停止位或无效
 * 过期或失效的样本不能继续供料；开始位必须连续稳定，停止位优先
 */
BufferAdcState BufferAdcSample::state(const uint32_t now) const {
    if (raw == BufferAdcState::invalid || now - sampled_at > SAMPLE_MAX_AGE_MS) return BufferAdcState::invalid;
    if (stop_latched && now - stopped_at < STOP_HOLD_MS) return BufferAdcState::stop;
    if (raw == BufferAdcState::start && now - changed_at < START_DEBOUNCE_MS) return BufferAdcState::hold;
    return raw;
}

/**
 * 判断当前通道是否已由一次真实初送请求解锁
 * @return 已初送、到位、准备完成或正在跟随时返回 true
 */
bool BufferAdcFeed::armed() const {
    return stage == Stage::initial || stage == Stage::arriving || stage == Stage::ready || stage == Stage::following;
}

/**
 * 根据打印机阶段与双微动状态推进送料决定
 * @param phase 当前通道已解码的请求阶段
 * @param sample 当前通道最近的安全档位
 * @param permitted 通道与电机可用且没有手动或停止互锁
 * @param now 当前毫秒时间
 * @return true 表示本轮应提交或维持进料；false 不授权任何正转
 * 初送不看停止位，到位后等停止位；跟随时保持上次决定。异常、预退料或停止使重复状态不能重新解锁
 */
bool BufferAdcFeed::run(const PrinterBufferPhase phase, const BufferAdcState sample, const bool permitted, const uint32_t now) {
    const bool new_initial = phase == PrinterBufferPhase::initial && previous != phase;
    previous = phase;
    if (new_initial) {
        stage = Stage::initial;
        fault = BufferAdcFault::none;
        since = now;
    }
    if (!armed()) return false;
    if (!permitted || phase == PrinterBufferPhase::inactive || phase == PrinterBufferPhase::stopped ||
        phase == PrinterBufferPhase::retract_pending || phase == PrinterBufferPhase::retracting) {
        stage = Stage::interlocked;
        return feeding = false;
    }
    if (sample == BufferAdcState::invalid) {
        fault = BufferAdcFault::invalid_input;
        stage = Stage::interlocked;
        return feeding = false;
    }
    if (stage == Stage::initial) {
        if (phase == PrinterBufferPhase::arriving) {
            stage = Stage::arriving;
            since = now;
        } else if (phase != PrinterBufferPhase::initial) {
            stage = Stage::interlocked; // 未见到位，不能把周期性使用态当作真实打印
            return feeding = false;
        } else if (now - since < INITIAL_CAP_MS) {
            return feeding = true;
        }
    }
    if (stage == Stage::arriving) {
        if (sample == BufferAdcState::stop) {
            stage = Stage::ready;
            return feeding = false;
        }
        if (now - since < BUFFER_FEED_CAP_MS) return feeding = true;
    }
    if (stage == Stage::ready || stage == Stage::following) {
        if (phase != PrinterBufferPhase::using_filament) return feeding = false;
        stage = Stage::following;
        if (sample == BufferAdcState::stop) return feeding = false;
        if (!feeding && sample == BufferAdcState::start) { feeding = true; since = now; }
        if (!feeding || now - since < BUFFER_FEED_CAP_MS) return feeding;
    }
    fault = BufferAdcFault::timeout;
    stage = Stage::interlocked;
    return feeding = false;
}
