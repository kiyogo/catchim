#include "render/TransitionEngine.h"
#include <cmath>
#include <cstddef>

namespace catchim::render {

namespace {

std::string_view typeVariant(std::string_view type) noexcept {
    const size_t separator = type.find('@');
    return separator == std::string_view::npos ? std::string_view{} : type.substr(separator + 1);
}

double motionWave(std::string_view type, double phase) noexcept {
    const double sine = std::sin(phase);
    const auto variant = typeVariant(type);
    if (variant == "triangle") {
        return (2.0 / 3.14159265358979323846) * std::asin(std::clamp(sine, -1.0, 1.0));
    }
    if (variant == "square") return sine >= 0.0 ? 1.0 : -1.0;
    if (variant == "soft") return std::copysign(std::sqrt(std::abs(sine)), sine);
    return sine;
}

} // namespace

std::string_view TransitionEngine::baseType(std::string_view type) noexcept {
    const size_t separator = type.find('@');
    return separator == std::string_view::npos ? type : type.substr(0, separator);
}

double TransitionEngine::progressForType(std::string_view type, double progress) noexcept {
    const double t = std::clamp(progress, 0.0, 1.0);
    const auto variant = typeVariant(type);
    if (variant == "linear") return t;
    if (variant == "ease_in") return t * t;
    if (variant == "ease_out") return 1.0 - (1.0 - t) * (1.0 - t);
    if (variant == "ease_in_out_cubic") {
        return t < .5 ? 4.0 * t * t * t
                      : 1.0 - std::pow(-2.0 * t + 2.0, 3.0) * .5;
    }
    if (variant == "ease_out_cubic") {
        const double inverse = 1.0 - t;
        return 1.0 - inverse * inverse * inverse;
    }
    return t;
}

void TransitionEngine::blend(
    uint8_t* dst,
    const uint8_t* frameA,
    const uint8_t* frameB,
    int32_t w,
    int32_t h,
    TransitionType type,
    double progress
) noexcept {
    if (!dst || !frameA || !frameB || w <= 0 || h <= 0) return;
    double t = std::clamp(progress, 0.0, 1.0);
    size_t totalPixels = static_cast<size_t>(w) * h;

    if (t <= 0.0) {
        for (size_t i = 0; i < totalPixels * 4; ++i) dst[i] = frameA[i];
        return;
    }
    if (t >= 1.0) {
        for (size_t i = 0; i < totalPixels * 4; ++i) dst[i] = frameB[i];
        return;
    }

    switch (type) {
        case TransitionType::Crossfade: {
            float tF = static_cast<float>(t);
            float invTF = 1.0f - tF;
            for (size_t i = 0; i < totalPixels; ++i) {
                dst[i * 4 + 0] = static_cast<uint8_t>(frameA[i * 4 + 0] * invTF + frameB[i * 4 + 0] * tF);
                dst[i * 4 + 1] = static_cast<uint8_t>(frameA[i * 4 + 1] * invTF + frameB[i * 4 + 1] * tF);
                dst[i * 4 + 2] = static_cast<uint8_t>(frameA[i * 4 + 2] * invTF + frameB[i * 4 + 2] * tF);
                dst[i * 4 + 3] = 255;
            }
            break;
        }

        case TransitionType::FadeToBlack: {
            if (t < 0.5) {
                float factor = static_cast<float>(1.0 - t * 2.0);
                for (size_t i = 0; i < totalPixels; ++i) {
                    dst[i * 4 + 0] = static_cast<uint8_t>(frameA[i * 4 + 0] * factor);
                    dst[i * 4 + 1] = static_cast<uint8_t>(frameA[i * 4 + 1] * factor);
                    dst[i * 4 + 2] = static_cast<uint8_t>(frameA[i * 4 + 2] * factor);
                    dst[i * 4 + 3] = 255;
                }
            } else {
                float factor = static_cast<float>((t - 0.5) * 2.0);
                for (size_t i = 0; i < totalPixels; ++i) {
                    dst[i * 4 + 0] = static_cast<uint8_t>(frameB[i * 4 + 0] * factor);
                    dst[i * 4 + 1] = static_cast<uint8_t>(frameB[i * 4 + 1] * factor);
                    dst[i * 4 + 2] = static_cast<uint8_t>(frameB[i * 4 + 2] * factor);
                    dst[i * 4 + 3] = 255;
                }
            }
            break;
        }

        case TransitionType::FadeToWhite: {
            if (t < 0.5) {
                float factor = static_cast<float>(t * 2.0);
                float invFactor = 1.0f - factor;
                for (size_t i = 0; i < totalPixels; ++i) {
                    dst[i * 4 + 0] = static_cast<uint8_t>(frameA[i * 4 + 0] * invFactor + 255.0f * factor);
                    dst[i * 4 + 1] = static_cast<uint8_t>(frameA[i * 4 + 1] * invFactor + 255.0f * factor);
                    dst[i * 4 + 2] = static_cast<uint8_t>(frameA[i * 4 + 2] * invFactor + 255.0f * factor);
                    dst[i * 4 + 3] = 255;
                }
            } else {
                float factor = static_cast<float>((t - 0.5) * 2.0);
                float invFactor = 1.0f - factor;
                for (size_t i = 0; i < totalPixels; ++i) {
                    dst[i * 4 + 0] = static_cast<uint8_t>(255.0f * invFactor + frameB[i * 4 + 0] * factor);
                    dst[i * 4 + 1] = static_cast<uint8_t>(255.0f * invFactor + frameB[i * 4 + 1] * factor);
                    dst[i * 4 + 2] = static_cast<uint8_t>(255.0f * invFactor + frameB[i * 4 + 2] * factor);
                    dst[i * 4 + 3] = 255;
                }
            }
            break;
        }

        case TransitionType::WipeLeft: {
            int32_t splitX = static_cast<int32_t>(w * t);
            for (int32_t y = 0; y < h; ++y) {
                for (int32_t x = 0; x < w; ++x) {
                    size_t idx = (static_cast<size_t>(y) * w + x) * 4;
                    const uint8_t* src = (x < splitX) ? frameB : frameA;
                    dst[idx + 0] = src[idx + 0];
                    dst[idx + 1] = src[idx + 1];
                    dst[idx + 2] = src[idx + 2];
                    dst[idx + 3] = 255;
                }
            }
            break;
        }

        case TransitionType::WipeRight: {
            int32_t splitX = static_cast<int32_t>(w * (1.0 - t));
            for (int32_t y = 0; y < h; ++y) {
                for (int32_t x = 0; x < w; ++x) {
                    size_t idx = (static_cast<size_t>(y) * w + x) * 4;
                    const uint8_t* src = (x >= splitX) ? frameB : frameA;
                    dst[idx + 0] = src[idx + 0];
                    dst[idx + 1] = src[idx + 1];
                    dst[idx + 2] = src[idx + 2];
                    dst[idx + 3] = 255;
                }
            }
            break;
        }

        case TransitionType::SlideLeft: {
            int32_t shift = static_cast<int32_t>(w * t);
            for (int32_t y = 0; y < h; ++y) {
                for (int32_t x = 0; x < w; ++x) {
                    size_t dstIdx = (static_cast<size_t>(y) * w + x) * 4;
                    if (x < w - shift) {
                        size_t srcIdx = (static_cast<size_t>(y) * w + (x + shift)) * 4;
                        dst[dstIdx + 0] = frameA[srcIdx + 0];
                        dst[dstIdx + 1] = frameA[srcIdx + 1];
                        dst[dstIdx + 2] = frameA[srcIdx + 2];
                    } else {
                        size_t srcIdx = (static_cast<size_t>(y) * w + (x - (w - shift))) * 4;
                        dst[dstIdx + 0] = frameB[srcIdx + 0];
                        dst[dstIdx + 1] = frameB[srcIdx + 1];
                        dst[dstIdx + 2] = frameB[srcIdx + 2];
                    }
                    dst[dstIdx + 3] = 255;
                }
            }
            break;
        }

        case TransitionType::SlideRight: {
            int32_t shift = static_cast<int32_t>(w * t);
            for (int32_t y = 0; y < h; ++y) {
                for (int32_t x = 0; x < w; ++x) {
                    size_t dstIdx = (static_cast<size_t>(y) * w + x) * 4;
                    if (x < shift) {
                        size_t srcIdx = (static_cast<size_t>(y) * w + (x + (w - shift))) * 4;
                        dst[dstIdx + 0] = frameB[srcIdx + 0];
                        dst[dstIdx + 1] = frameB[srcIdx + 1];
                        dst[dstIdx + 2] = frameB[srcIdx + 2];
                    } else {
                        size_t srcIdx = (static_cast<size_t>(y) * w + (x - shift)) * 4;
                        dst[dstIdx + 0] = frameA[srcIdx + 0];
                        dst[dstIdx + 1] = frameA[srcIdx + 1];
                        dst[dstIdx + 2] = frameA[srcIdx + 2];
                    }
                    dst[dstIdx + 3] = 255;
                }
            }
            break;
        }

        case TransitionType::ZoomIn: {
            float tF = static_cast<float>(t);
            float scale = std::max(0.01f, tF);
            double centerX = w / 2.0;
            double centerY = h / 2.0;

            for (int32_t y = 0; y < h; ++y) {
                for (int32_t x = 0; x < w; ++x) {
                    size_t dstIdx = (static_cast<size_t>(y) * w + x) * 4;

                    double srcBX = (x - centerX) / scale + centerX;
                    double srcBY = (y - centerY) / scale + centerY;

                    if (srcBX >= 0 && srcBX < w && srcBY >= 0 && srcBY < h) {
                        int32_t bx = static_cast<int32_t>(srcBX);
                        int32_t by = static_cast<int32_t>(srcBY);
                        size_t bIdx = (static_cast<size_t>(by) * w + bx) * 4;
                        // Alpha blend between frameA and scaled frameB
                        dst[dstIdx + 0] = static_cast<uint8_t>(frameA[dstIdx + 0] * (1.0f - tF) + frameB[bIdx + 0] * tF);
                        dst[dstIdx + 1] = static_cast<uint8_t>(frameA[dstIdx + 1] * (1.0f - tF) + frameB[bIdx + 1] * tF);
                        dst[dstIdx + 2] = static_cast<uint8_t>(frameA[dstIdx + 2] * (1.0f - tF) + frameB[bIdx + 2] * tF);
                    } else {
                        dst[dstIdx + 0] = frameA[dstIdx + 0];
                        dst[dstIdx + 1] = frameA[dstIdx + 1];
                        dst[dstIdx + 2] = frameA[dstIdx + 2];
                    }
                    dst[dstIdx + 3] = 255;
                }
            }
            break;
        }
    }
}

void TransitionEngine::applyIncomingClipTransform(
    Transform& transform,
    const std::string& type,
    double progress,
    double canvasWidth,
    double outputScaleX
) noexcept {
    const auto kind = baseType(type);
    const double t = progressForType(type, progress);
    if (kind == "slide_left") {
        transform.positionX -= canvasWidth * (1.0 - t) * outputScaleX;
    } else if (kind == "slide_right") {
        transform.positionX += canvasWidth * (1.0 - t) * outputScaleX;
    } else if (kind == "zoom_in") {
        const double scale = .08 + .92 * t;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "zoom_out") {
        const double scale = 1.8 - .8 * t;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "push_up") {
        transform.positionY += .72 * canvasWidth * (1.0 - t) * outputScaleX;
    } else if (kind == "push_down") {
        transform.positionY -= .72 * canvasWidth * (1.0 - t) * outputScaleX;
    }
}

void TransitionEngine::applyClipInMotion(
    Transform& transform,
    const std::string& type,
    double progress,
    double canvasWidth,
    double canvasHeight,
    double outputScaleX,
    double outputScaleY,
    double& wipeProgress,
    bool& wipeFromRight,
    int* wipeMode
) noexcept {
    constexpr double pi = 3.14159265358979323846;
    const auto kind = baseType(type);
    const double t = std::clamp(progress, 0.0, 1.0);
    const double p = typeVariant(type).empty()
        ? t * t * (3.0 - 2.0 * t) : progressForType(type, t);
    if (kind == "fade") {
        transform.opacity *= p;
    } else if (kind == "zoom") {
        const double scale = .18 + .82 * p;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "pop_in") {
        const double pop = std::clamp(p + .18 * std::sin(pi * p), 0.0, 1.0);
        const double scale = .08 + .92 * pop;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "drop_in") {
        const double drop = std::clamp(p + .14 * std::sin(pi * p), 0.0, 1.0);
        transform.positionY -= canvasHeight * (1.0 - drop) * outputScaleY;
    } else if (kind == "slide_left") {
        transform.positionX -= canvasWidth * (1.0 - p) * outputScaleX;
    } else if (kind == "slide_right") {
        transform.positionX += canvasWidth * (1.0 - p) * outputScaleX;
    } else if (kind == "slide_top") {
        transform.positionY -= canvasHeight * (1.0 - p) * outputScaleY;
    } else if (kind == "slide_bottom") {
        transform.positionY += canvasHeight * (1.0 - p) * outputScaleY;
    } else if (kind == "spin") {
        const double scale = .35 + .65 * p;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
        transform.rotate -= 180.0 * (1.0 - p);
    } else if (kind == "bounce") {
        const double bounce = std::abs(std::sin(p * 5.0 * pi));
        transform.positionY += canvasHeight * (1.0 - p) * (.18 + .08 * bounce) * outputScaleY;
        transform.scaleX *= .88 + .12 * p;
        transform.scaleY *= .88 + .12 * p;
    } else if (kind == "elastic_in") {
        const double elastic = std::clamp(1.0 - std::exp(-7.0 * p) * std::cos(10.0 * pi * p), 0.0, 1.2);
        const double scale = .12 + .88 * elastic;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "flip_in_x") {
        transform.scaleX *= .05 + .95 * p;
    } else if (kind == "flip_in_y") {
        transform.scaleY *= .05 + .95 * p;
    } else if (kind == "tilt_in") {
        transform.rotate -= 24.0 * (1.0 - p);
        const double scale = .92 + .08 * p;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "whip_left" || kind == "whip_right") {
        const double direction = kind == "whip_left" ? -1.0 : 1.0;
        transform.positionX += direction * canvasWidth * (1.0 - p) * outputScaleX;
        transform.rotate += direction * 14.0 * (1.0 - p);
    } else if (kind == "wipe_left" || kind == "wipe_right" || kind == "wipe_up" ||
               kind == "wipe_down" || kind == "iris" || kind == "diamond" ||
               kind == "center_split" || kind == "blinds") {
        wipeProgress = p;
        if (kind == "wipe_right") wipeFromRight = true;
        if (wipeMode) {
            if (kind == "wipe_right") *wipeMode = 1;
            else if (kind == "wipe_down") *wipeMode = 2;
            else if (kind == "wipe_up") *wipeMode = 3;
            else if (kind == "iris") *wipeMode = 4;
            else if (kind == "diamond") *wipeMode = 5;
            else if (kind == "center_split") *wipeMode = 6;
            else if (kind == "blinds") *wipeMode = 7;
            else *wipeMode = 0;
        }
    }
}

void TransitionEngine::applyClipOutMotion(
    Transform& transform,
    const std::string& type,
    double progress,
    double canvasWidth,
    double canvasHeight,
    double outputScaleX,
    double outputScaleY,
    double& wipeProgress,
    bool& wipeFromRight,
    int* wipeMode
) noexcept {
    constexpr double pi = 3.14159265358979323846;
    const auto kind = baseType(type);
    const double t = std::clamp(progress, 0.0, 1.0);
    const double p = typeVariant(type).empty()
        ? t * t * (3.0 - 2.0 * t) : progressForType(type, t);
    if (kind == "fade") {
        transform.opacity *= 1.0 - p;
    } else if (kind == "zoom_out") {
        const double scale = 1.0 - .82 * p;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "pop_out") {
        const double pop = std::clamp(p + .18 * std::sin(pi * p), 0.0, 1.0);
        const double scale = 1.0 - .92 * pop;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "drop_out") {
        const double drop = std::clamp(p + .14 * std::sin(pi * p), 0.0, 1.0);
        transform.positionY += canvasHeight * drop * outputScaleY;
    } else if (kind == "slide_left") {
        transform.positionX -= canvasWidth * p * outputScaleX;
    } else if (kind == "slide_right") {
        transform.positionX += canvasWidth * p * outputScaleX;
    } else if (kind == "slide_top") {
        transform.positionY -= canvasHeight * p * outputScaleY;
    } else if (kind == "slide_bottom") {
        transform.positionY += canvasHeight * p * outputScaleY;
    } else if (kind == "spin") {
        const double scale = 1.0 - .65 * p;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
        transform.rotate += 180.0 * p;
    } else if (kind == "bounce") {
        const double bounce = std::abs(std::sin(p * 5.0 * pi));
        transform.positionY -= canvasHeight * p * (.18 + .08 * bounce) * outputScaleY;
        const double scale = 1.0 - .12 * p;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "elastic_out") {
        const double elastic = std::clamp(1.0 - std::exp(-7.0 * p) * std::cos(10.0 * pi * p), 0.0, 1.2);
        const double scale = 1.0 - .88 * elastic;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "flip_out_x") {
        transform.scaleX *= 1.0 - .95 * p;
    } else if (kind == "flip_out_y") {
        transform.scaleY *= 1.0 - .95 * p;
    } else if (kind == "tilt_out") {
        transform.rotate += 24.0 * p;
        const double scale = 1.0 - .08 * p;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "whip_left" || kind == "whip_right") {
        const double direction = kind == "whip_left" ? -1.0 : 1.0;
        transform.positionX += direction * canvasWidth * p * outputScaleX;
        transform.rotate += direction * 14.0 * p;
    } else if (kind == "wipe_left" || kind == "wipe_right" || kind == "wipe_up" ||
               kind == "wipe_down" || kind == "iris" || kind == "diamond" ||
               kind == "center_split" || kind == "blinds") {
        wipeProgress = 1.0 - p;
        if (kind == "wipe_right") wipeFromRight = true;
        if (wipeMode) {
            if (kind == "wipe_right") *wipeMode = 1;
            else if (kind == "wipe_down") *wipeMode = 2;
            else if (kind == "wipe_up") *wipeMode = 3;
            else if (kind == "iris") *wipeMode = 4;
            else if (kind == "diamond") *wipeMode = 5;
            else if (kind == "center_split") *wipeMode = 6;
            else if (kind == "blinds") *wipeMode = 7;
            else *wipeMode = 0;
        }
    }
}

void TransitionEngine::applyClipLoopMotion(
    Transform& transform,
    const std::string& type,
    double clipElapsed,
    double period,
    double outputScaleX,
    double outputScaleY
) noexcept {
    constexpr double pi = 3.14159265358979323846;
    const auto kind = baseType(type);
    const auto variant = typeVariant(type);
    const double safePeriod = std::clamp(period, .1, 10.0);
    const double phase = 2.0 * pi * clipElapsed / safePeriod;
    const double wave = motionWave(type, phase);
    if (kind == "pulse") {
        transform.opacity *= .78 + .22 * (wave + 1.0) * .5;
    } else if (kind == "blink") {
        // A centered threshold gives the sine, triangle, square, and soft
        // variants visibly different duty cycles at normal video frame rates.
        transform.opacity *= wave > .5 ? 1.0 : .22;
    } else if (kind == "zoom_pulse") {
        const double scale = 1.0 + .07 * wave;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "shake") {
        transform.positionX += 7.0 * wave * outputScaleX;
        transform.positionY += 5.0 * motionWave(type, phase * 1.37) * outputScaleY;
    } else if (kind == "rotate_loop") {
        if (variant.empty()) {
            transform.rotate += std::fmod(360.0 * clipElapsed / safePeriod, 360.0);
        } else {
            const double cycle = std::fmod(std::max(0.0, clipElapsed / safePeriod), 1.0);
            double amount = cycle;
            if (variant == "triangle") amount = 1.0 - std::abs(2.0 * cycle - 1.0);
            else if (variant == "square") amount = std::floor(cycle * 4.0) / 4.0;
            else if (variant == "soft") amount = .5 - .5 * std::cos(2.0 * pi * cycle);
            transform.rotate += amount * 360.0;
        }
    } else if (kind == "float") {
        transform.positionY -= 12.0 * wave * outputScaleY;
    } else if (kind == "sway") {
        transform.rotate += 4.0 * wave;
    } else if (kind == "pendulum") {
        transform.rotate += 12.0 * wave;
    } else if (kind == "drift") {
        transform.positionX += 18.0 * wave * outputScaleX;
        transform.positionY += 8.0 * motionWave(type, phase + pi / 2.0) * outputScaleY;
    } else if (kind == "breathe") {
        const double scale = 1.0 + .055 * wave;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "wobble") {
        transform.rotate += 7.0 * motionWave(type, phase * 2.0);
        transform.scaleX *= 1.0 + .035 * wave;
        transform.scaleY *= 1.0 - .035 * wave;
    } else if (kind == "heartbeat") {
        const double beat = std::pow(std::max(0.0, wave), 6.0);
        const double scale = 1.0 + .08 * beat;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
    } else if (kind == "flicker") {
        transform.opacity *= .55 + .45 * (.5 + .5 * motionWave(type, phase * 7.0));
    } else if (kind == "bounce_loop") {
        transform.positionY -= 10.0 * std::abs(wave) * outputScaleY;
    } else if (kind == "jitter") {
        transform.positionX += 3.0 * motionWave(type, phase * 13.0) * outputScaleX;
        transform.positionY += 3.0 * motionWave(type, phase * 17.0 + pi / 2.0) * outputScaleY;
    } else if (kind == "orbit") {
        transform.positionX += 18.0 * wave * outputScaleX;
        transform.positionY -= 10.0 * motionWave(type, phase + pi / 2.0) * outputScaleY;
    } else if (kind == "squash") {
        transform.scaleX *= 1.0 + .065 * wave;
        transform.scaleY *= 1.0 - .065 * wave;
    } else if (kind == "flash") {
        transform.opacity *= wave > .78 ? .42 : 1.0;
    } else if (kind == "spin_pulse") {
        const double scale = 1.0 + .045 * wave;
        transform.scaleX *= scale;
        transform.scaleY *= scale;
        transform.rotate += 6.0 * wave;
    }
}

void TransitionEngine::applyWipeMask(
    std::vector<uint8_t>& rgbaPixels,
    int32_t width,
    int32_t height,
    double progress,
    bool revealFromRight
) noexcept {
    applyWipeMask(rgbaPixels, width, height, progress, revealFromRight ? 1 : 0);
}

void TransitionEngine::applyWipeMask(
    std::vector<uint8_t>& rgbaPixels,
    int32_t width,
    int32_t height,
    double progress,
    int wipeMode
) noexcept {
    if (width <= 0 || height <= 0) return;
    const size_t requiredBytes = static_cast<size_t>(width) *
        static_cast<size_t>(height) * 4;
    if (rgbaPixels.size() < requiredBytes) return;

    const double amount = std::clamp(progress, 0.0, 1.0);
    const int32_t revealWidth = static_cast<int32_t>(std::lround(width * amount));
    const int32_t revealHeight = static_cast<int32_t>(std::lround(height * amount));
    const double centerX = (width - 1) * .5;
    const double centerY = (height - 1) * .5;
    const double radius = std::hypot(std::max(0.0, centerX), std::max(0.0, centerY));
    for (int32_t y = 0; y < height; ++y) {
        for (int32_t x = 0; x < width; ++x) {
            bool visible = false;
            switch (wipeMode) {
                case 1: visible = x >= width - revealWidth; break;
                case 2: visible = y < revealHeight; break;
                case 3: visible = y >= height - revealHeight; break;
                case 4: visible = std::hypot(x - centerX, y - centerY) <= radius * amount; break;
                case 5: {
                    const double nx = std::abs(x - centerX) / std::max(1.0, centerX);
                    const double ny = std::abs(y - centerY) / std::max(1.0, centerY);
                    visible = nx + ny <= 2.0 * amount;
                    break;
                }
                case 6:
                    visible = std::abs(x - centerX) <= centerX * amount;
                    break;
                case 7: {
                    const int32_t stripeWidth = std::max<int32_t>(2, width / 8);
                    const double stripeProgress = static_cast<double>(x % stripeWidth) / stripeWidth;
                    visible = stripeProgress < amount;
                    break;
                }
                default: visible = x < revealWidth; break;
            }
            if (!visible) {
                rgbaPixels[(static_cast<size_t>(y) * width + x) * 4 + 3] = 0;
            }
        }
    }
}

void TransitionEngine::applyFadeFromColor(
    std::vector<uint8_t>& rgbaPixels,
    double progress,
    bool fromWhite
) noexcept {
    const double t = std::clamp(progress, 0.0, 1.0);
    for (size_t i = 0; i + 3 < rgbaPixels.size(); i += 4) {
        for (size_t channel = 0; channel < 3; ++channel) {
            const double source = rgbaPixels[i + channel];
            const double value = fromWhite ? 255.0 * (1.0 - t) + source * t : source * t;
            rgbaPixels[i + channel] = static_cast<uint8_t>(
                std::clamp(std::lround(value), 0l, 255l));
        }
    }
}

double TransitionEngine::applyFadeThroughColorTransition(
    std::vector<uint8_t>& rgbaPixels,
    double progress,
    bool throughWhite
) noexcept {
    const double t = std::clamp(progress, 0.0, 1.0);
    if (t < 0.5) {
        const uint8_t color = throughWhite ? 255 : 0;
        for (size_t i = 0; i + 3 < rgbaPixels.size(); i += 4) {
            rgbaPixels[i] = color;
            rgbaPixels[i + 1] = color;
            rgbaPixels[i + 2] = color;
        }
        return t * 2.0;
    }

    applyFadeFromColor(rgbaPixels, (t - 0.5) * 2.0, throughWhite);
    return 1.0;
}

} // namespace catchim::render
