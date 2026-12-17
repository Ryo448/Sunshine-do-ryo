/**
 * @file src/platform/windows/webrtc_mic_dsp.h
 * @brief Post-NetEq gain ramping, soft limiting, mute fading, and format conversion helpers.
 */

#ifndef SRC_PLATFORM_WINDOWS_WEBRTC_MIC_DSP_H_
#define SRC_PLATFORM_WINDOWS_WEBRTC_MIC_DSP_H_

// standard includes
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace webrtc_mic {
  /**
   * @brief Smoothly applies user gain (0..300%), mute fade-in/out, and soft limiting to mono 48 kHz PCM.
   */
  class dsp_processor_t {
  public:
    /**
     * @brief Soft-limiter knee threshold in normalized float amplitude (~ -2 dBFS).
     */
    static constexpr float limiter_knee = 0.80f;

    /**
     * @brief Number of samples over which gain/mute transitions ramp (5 ms at 48 kHz).
     */
    static constexpr std::size_t ramp_samples = 240u;

    /**
     * @brief Process a block of mono 48 kHz int16 samples from NetEq into normalized float32 samples.
     *
     * @param input Source int16 mono samples.
     * @param output Destination float32 mono buffer (may not alias `input`; size >= `count`).
     * @param count Number of samples to process.
     * @param muted True when user mute is active (ramps target gain smoothly to 0).
     * @param gain_percent Requested gain in percent (`0..300`).
     */
    void process_to_float(const std::int16_t *input, float *output, std::size_t count, bool muted, int gain_percent) noexcept {
      const float target_gain = muted ? 0.0f : static_cast<float>(std::clamp(gain_percent, 0, 300)) / 100.0f;
      const float step_limit = 3.0f / static_cast<float>(ramp_samples);

      for (std::size_t i = 0; i < count; ++i) {
        if (current_gain < target_gain) {
          current_gain = std::min(target_gain, current_gain + step_limit);
        } else if (current_gain > target_gain) {
          current_gain = std::max(target_gain, current_gain - step_limit);
        }

        const float raw = (static_cast<float>(input[i]) / 32768.0f) * current_gain;
        const float limited = soft_limit(raw);
        if (limited != raw) {
          ++limited_samples;
        }
        output[i] = limited;

        const float abs_val = std::fabs(limited);
        if (abs_val > peak_amplitude) {
          peak_amplitude = abs_val;
        }
        energy_sum += static_cast<double>(limited) * static_cast<double>(limited);
        ++processed_samples;
      }
    }

    /**
     * @brief Process a block of mono 48 kHz int16 samples into gain-adjusted, soft-limited int16 samples.
     *
     * @param input Source int16 mono samples.
     * @param output Destination int16 mono buffer (may alias `input`).
     * @param count Number of samples to process.
     * @param muted True when user mute is active.
     * @param gain_percent Requested gain in percent (`0..300`).
     */
    void process_to_int16(const std::int16_t *input, std::int16_t *output, std::size_t count, bool muted, int gain_percent) noexcept {
      const float target_gain = muted ? 0.0f : static_cast<float>(std::clamp(gain_percent, 0, 300)) / 100.0f;
      const float step_limit = 3.0f / static_cast<float>(ramp_samples);

      for (std::size_t i = 0; i < count; ++i) {
        if (current_gain < target_gain) {
          current_gain = std::min(target_gain, current_gain + step_limit);
        } else if (current_gain > target_gain) {
          current_gain = std::max(target_gain, current_gain - step_limit);
        }

        const float raw = (static_cast<float>(input[i]) / 32768.0f) * current_gain;
        const float limited = soft_limit(raw);
        if (limited != raw) {
          ++limited_samples;
        }
        const float abs_val = std::fabs(limited);
        if (abs_val > peak_amplitude) {
          peak_amplitude = abs_val;
        }
        energy_sum += static_cast<double>(limited) * static_cast<double>(limited);
        ++processed_samples;

        const long quantized = std::lround(static_cast<double>(limited) * 32767.0);
        output[i] = static_cast<std::int16_t>(std::clamp<long>(quantized, -32768L, 32767L));
      }
    }

    /**
     * @brief Softly compress peaks above `limiter_knee` into `[-1.0, 1.0]` without hard clipping.
     *
     * @param x Input sample.
     * @return Soft-limited sample in `[-1.0, 1.0]`.
     */
    static float soft_limit(float x) noexcept {
      const float ax = std::fabs(x);
      if (ax <= limiter_knee) {
        return x;
      }
      const float headroom = 1.0f - limiter_knee;
      const float over = (ax - limiter_knee) / headroom;
      const float compressed = limiter_knee + headroom * std::tanh(over);
      const float signed_out = x >= 0.0f ? compressed : -compressed;
      return std::clamp(signed_out, -1.0f, 1.0f);
    }

    /**
     * @brief Return total samples processed so far.
     * @return Sample count.
     */
    std::uint64_t total_samples() const noexcept {
      return processed_samples;
    }

    /**
     * @brief Return number of samples shaped by the soft limiter.
     * @return Limited sample count.
     */
    std::uint64_t total_limited_samples() const noexcept {
      return limited_samples;
    }

    /**
     * @brief Return peak normalized amplitude observed.
     * @return Peak amplitude in `[0.0, 1.0]`.
     */
    float peak() const noexcept {
      return peak_amplitude;
    }

    /**
     * @brief Return overall RMS level in dBFS (`-120.0` when silent).
     * @return RMS level in dBFS.
     */
    double rms_dbfs() const noexcept {
      if (processed_samples == 0 || energy_sum <= 0.0) {
        return -120.0;
      }
      const double rms = std::sqrt(energy_sum / static_cast<double>(processed_samples));
      return 20.0 * std::log10(std::max(rms, 1e-6));
    }

  private:
    float current_gain = 1.0f;  ///< Smoothed linear gain currently applied.
    std::uint64_t processed_samples = 0;  ///< Total mono samples processed.
    std::uint64_t limited_samples = 0;  ///< Count of samples attenuated by the soft limiter.
    float peak_amplitude = 0.0f;  ///< Peak output amplitude observed.
    double energy_sum = 0.0;  ///< Sum of squared output samples for RMS calculation.
  };

  /**
   * @brief Linearly resample mono float32 audio from `src_rate` to `dst_rate` and upmix to `dst_channels`.
   *
   * When `src_rate == dst_rate`, performs exact 1:1 mono-to-N-channel duplication without interpolation.
   *
   * @param src Source mono float32 buffer of length `src_frames`.
   * @param src_frames Number of source frames.
   * @param src_rate Source sample rate in Hz.
   * @param dst_interleaved Destination interleaved float32 buffer of size `dst_frames * dst_channels`.
   * @param dst_frames Number of destination frames to write.
   * @param dst_rate Destination sample rate in Hz.
   * @param dst_channels Number of channels per destination frame (>= 1).
   */
  inline void mono_f32_to_interleaved(
    const float *src,
    std::size_t src_frames,
    std::uint32_t src_rate,
    float *dst_interleaved,
    std::size_t dst_frames,
    std::uint32_t dst_rate,
    std::uint16_t dst_channels
  ) noexcept {
    if (!src || !dst_interleaved || src_frames == 0 || dst_frames == 0 || dst_channels == 0 || src_rate == 0 || dst_rate == 0) {
      return;
    }

    if (src_rate == dst_rate && src_frames >= dst_frames) {
      for (std::size_t i = 0; i < dst_frames; ++i) {
        const float sample = src[i];
        for (std::uint16_t c = 0; c < dst_channels; ++c) {
          dst_interleaved[i * dst_channels + c] = sample;
        }
      }
      return;
    }

    const double step = static_cast<double>(src_rate) / static_cast<double>(dst_rate);
    for (std::size_t i = 0; i < dst_frames; ++i) {
      const double pos = static_cast<double>(i) * step;
      const auto idx0 = static_cast<std::size_t>(pos);
      const std::size_t idx1 = std::min(idx0 + 1, src_frames - 1);
      const float frac = static_cast<float>(pos - static_cast<double>(idx0));
      const float s0 = src[std::min(idx0, src_frames - 1)];
      const float s1 = src[idx1];
      const float sample = s0 + (s1 - s0) * frac;
      for (std::uint16_t c = 0; c < dst_channels; ++c) {
        dst_interleaved[i * dst_channels + c] = sample;
      }
    }
  }
}  // namespace webrtc_mic

#endif  // SRC_PLATFORM_WINDOWS_WEBRTC_MIC_DSP_H_
