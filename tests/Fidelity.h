#pragma once
#include <algorithm>
#include <cmath>
#include <numbers>
#include <span>

namespace qualification {
inline constexpr double amplitude = 0.05;
inline double phase(unsigned hz, size_t frame, unsigned rate) {
    return 2 * std::numbers::pi * hz * (frame % rate) / rate;
}
inline float tone(unsigned hz, size_t frame, unsigned rate) {
    return float(amplitude * std::sin(phase(hz, frame, rate)));
}
struct Metrics {
    double rms{}, peak{}, magnitude{}, maxAbsDiff{};
    bool valid() const {
        return std::abs(rms - amplitude / std::sqrt(2.)) < 1e-5 && std::abs(peak - amplitude) < 0.001 &&
               std::abs(magnitude - amplitude) < 1e-5 && maxAbsDiff < 1e-5;
    }
};
// Analyze an integral number of cycles. Only phase is fitted. The reference
// amplitude stays fixed so attenuation, channel swaps and mute all fail.
inline Metrics analyze(std::span<const float> data, unsigned hz, unsigned rate) {
    Metrics m;
    if (data.empty())
        return m;
    double sine = 0, cosine = 0;
    for (size_t i = 0; i < data.size(); ++i) {
        double x = data[i];
        m.rms += x * x;
        m.peak = std::max(m.peak, std::abs(x));
        const auto angle = phase(hz, i, rate);
        sine += x * std::sin(angle);
        cosine += x * std::cos(angle);
    }
    m.rms = std::sqrt(m.rms / double(data.size()));
    m.magnitude = 2 * std::hypot(sine, cosine) / double(data.size());
    auto shift = std::atan2(cosine, sine);
    for (size_t i = 0; i < data.size(); ++i)
        m.maxAbsDiff =
            std::max(m.maxAbsDiff, std::abs(data[i] - amplitude * std::sin(phase(hz, i, rate) + shift)));
    return m;
}
} // namespace qualification
