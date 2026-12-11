#include "Compositor.h"
#include "render/effects/BlurEffect.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <numeric>

#if defined(HAVE_QT6)
#include <QImage>
#include <QPainter>
#endif

namespace catchim::render {

Compositor::Compositor(int32_t width, int32_t height)
    : width_(width)
    , height_(height)
{
    output_.width = width_;
    output_.height = height_;
    output_.rgbaPixels.resize(width_ * height_ * 4, 0);
    clear(0, 0, 0, 255);
}

void Compositor::setCanvasSize(int32_t width, int32_t height) {
    if(width==width_&&height==height_)return;
    width_ = width;
    height_ = height;
    output_.width = width_;
    output_.height = height_;
    output_.rgbaPixels.resize(width_ * height_ * 4);
    clear(0, 0, 0, 255);
}

void Compositor::clear(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    uint8_t* dst = output_.rgbaPixels.data();
    size_t totalPixels = width_ * height_;
    for (size_t i = 0; i < totalPixels; ++i) {
        dst[i * 4 + 0] = r;
        dst[i * 4 + 1] = g;
        dst[i * 4 + 2] = b;
        dst[i * 4 + 3] = a;
    }
}

void Compositor::compositeLayer(const RenderLayer& layer) {
    if (layer.rgbaPixels.empty() || layer.sourceWidth <= 0 || layer.sourceHeight <= 0) {
        return;
    }

    double opacity = std::clamp(layer.transform.opacity, 0.0, 1.0);
    if (opacity <= 0.0) return;

    int32_t srcW = layer.sourceWidth;
    int32_t srcH = layer.sourceHeight;
    const uint8_t* src = layer.rgbaPixels.data();
    uint8_t* dst = output_.rgbaPixels.data();

    // Fast-path: 1:1 match canvas dimensions and default transform
    if (srcW == width_ && srcH == height_ && layer.transform.isDefault()) {
        for (size_t i = 0; i < static_cast<size_t>(srcW * srcH); ++i) {
            uint8_t sr = src[i * 4 + 0];
            uint8_t sg = src[i * 4 + 1];
            uint8_t sb = src[i * 4 + 2];
            uint8_t sa = static_cast<uint8_t>(src[i * 4 + 3] * opacity);

            if (sa == 255) {
                dst[i * 4 + 0] = sr;
                dst[i * 4 + 1] = sg;
                dst[i * 4 + 2] = sb;
                dst[i * 4 + 3] = 255;
            } else if (sa > 0) {
                float alpha = sa / 255.0f;
                float invAlpha = 1.0f - alpha;
                dst[i * 4 + 0] = static_cast<uint8_t>(sr * alpha + dst[i * 4 + 0] * invAlpha);
                dst[i * 4 + 1] = static_cast<uint8_t>(sg * alpha + dst[i * 4 + 1] * invAlpha);
                dst[i * 4 + 2] = static_cast<uint8_t>(sb * alpha + dst[i * 4 + 2] * invAlpha);
                dst[i * 4 + 3] = 255;
            }
        }
        return;
    }

#if defined(HAVE_QT6)
    // Hardware-accelerated transformation pipeline using QPainter
    QImage dstImg(output_.rgbaPixels.data(), width_, height_, width_ * 4, QImage::Format_RGBA8888);
    QImage srcImg(const_cast<uint8_t*>(src), srcW, srcH, srcW * 4, QImage::Format_RGBA8888);

    QPainter painter(&dstImg);
    if (painter.isActive()) {
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setRenderHint(QPainter::SmoothPixmapTransform, true);

        // Blend modes
        const std::string& bm = layer.transform.blendMode;
        if (bm == "multiply") {
            painter.setCompositionMode(QPainter::CompositionMode_Multiply);
        } else if (bm == "screen") {
            painter.setCompositionMode(QPainter::CompositionMode_Screen);
        } else if (bm == "overlay") {
            painter.setCompositionMode(QPainter::CompositionMode_Overlay);
        } else if (bm == "darken") {
            painter.setCompositionMode(QPainter::CompositionMode_Darken);
        } else if (bm == "lighten") {
            painter.setCompositionMode(QPainter::CompositionMode_Lighten);
        } else if (bm == "color_dodge") {
            painter.setCompositionMode(QPainter::CompositionMode_ColorDodge);
        } else {
            painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
        }

        painter.setOpacity(opacity);

        // Center on canvas + position offset
        double cx = (width_ / 2.0) + layer.transform.positionX;
        double cy = (height_ / 2.0) + layer.transform.positionY;
        painter.translate(cx, cy);

        // Rotation around center
        if (std::abs(layer.transform.rotate) > 0.001) {
            painter.rotate(layer.transform.rotate);
        }

        // Scale & Flip
        double sx = layer.transform.scaleX * (layer.transform.flipX ? -1.0 : 1.0);
        double sy = layer.transform.scaleY * (layer.transform.flipY ? -1.0 : 1.0);
        painter.scale(sx, sy);

        // Draw image centered at origin
        painter.drawImage(QRectF(-srcW / 2.0, -srcH / 2.0, srcW, srcH), srcImg);
        painter.end();
        return;
    }
#endif

    // Fallback software blitter (for non-Qt environment)
    double scaleX = layer.transform.scaleX;
    double scaleY = layer.transform.scaleY;
    int32_t targetW = static_cast<int32_t>(srcW * scaleX);
    int32_t targetH = static_cast<int32_t>(srcH * scaleY);
    if (targetW <= 0 || targetH <= 0) return;

    int32_t startX = static_cast<int32_t>((width_ - targetW) / 2 + layer.transform.positionX);
    int32_t startY = static_cast<int32_t>((height_ - targetH) / 2 + layer.transform.positionY);

    for (int32_t dy = 0; dy < targetH; ++dy) {
        int32_t cy = startY + dy;
        if (cy < 0 || cy >= height_) continue;

        int32_t sy = (dy * srcH) / targetH;
        if (layer.transform.flipY) sy = srcH - 1 - sy;

        for (int32_t dx = 0; dx < targetW; ++dx) {
            int32_t cx = startX + dx;
            if (cx < 0 || cx >= width_) continue;

            int32_t sx = (dx * srcW) / targetW;
            if (layer.transform.flipX) sx = srcW - 1 - sx;

            size_t srcIdx = (sy * srcW + sx) * 4;
            size_t dstIdx = (cy * width_ + cx) * 4;

            uint8_t sr = src[srcIdx + 0];
            uint8_t sg = src[srcIdx + 1];
            uint8_t sb = src[srcIdx + 2];
            uint8_t sa = static_cast<uint8_t>(src[srcIdx + 3] * opacity);

            if (sa == 255) {
                dst[dstIdx + 0] = sr;
                dst[dstIdx + 1] = sg;
                dst[dstIdx + 2] = sb;
                dst[dstIdx + 3] = 255;
            } else if (sa > 0) {
                float alpha = sa / 255.0f;
                float invAlpha = 1.0f - alpha;
                dst[dstIdx + 0] = static_cast<uint8_t>(sr * alpha + dst[dstIdx + 0] * invAlpha);
                dst[dstIdx + 1] = static_cast<uint8_t>(sg * alpha + dst[dstIdx + 1] * invAlpha);
                dst[dstIdx + 2] = static_cast<uint8_t>(sb * alpha + dst[dstIdx + 2] * invAlpha);
                dst[dstIdx + 3] = 255;
            }
        }
    }
}

void Compositor::applyColorGrading(
    uint8_t* pixels,
    int32_t w,
    int32_t h,
    double brightness,
    double contrast,
    double saturation
) {
    if (!pixels || w <= 0 || h <= 0) return;
    size_t total = w * h;

    float bright = static_cast<float>(brightness);
    float cont = static_cast<float>(contrast + 1.0);
    float sat = static_cast<float>(saturation + 1.0);

    for (size_t i = 0; i < total; ++i) {
        float r = pixels[i * 4 + 0] / 255.0f;
        float g = pixels[i * 4 + 1] / 255.0f;
        float b = pixels[i * 4 + 2] / 255.0f;

        // Brightness & Contrast
        r = (r - 0.5f) * cont + 0.5f + bright;
        g = (g - 0.5f) * cont + 0.5f + bright;
        b = (b - 0.5f) * cont + 0.5f + bright;

        // Saturation
        float gray = 0.299f * r + 0.587f * g + 0.114f * b;
        r = gray + (r - gray) * sat;
        g = gray + (g - gray) * sat;
        b = gray + (b - gray) * sat;

        pixels[i * 4 + 0] = static_cast<uint8_t>(std::clamp(r * 255.0f, 0.0f, 255.0f));
        pixels[i * 4 + 1] = static_cast<uint8_t>(std::clamp(g * 255.0f, 0.0f, 255.0f));
        pixels[i * 4 + 2] = static_cast<uint8_t>(std::clamp(b * 255.0f, 0.0f, 255.0f));
    }
}

void Compositor::applyColorGrading(
    uint8_t* pixels,
    int32_t w,
    int32_t h,
    const ColorGradingSettings& settings
) {
    if (!pixels || w <= 0 || h <= 0) return;

    const auto bounded = [](double value, double minimum, double maximum, double fallback) {
        return std::clamp(std::isfinite(value) ? value : fallback, minimum, maximum);
    };
    const float brightness = static_cast<float>(bounded(settings.brightness, -1.0, 1.0, 0.0));
    const float contrast = static_cast<float>(bounded(settings.contrast, -1.0, 1.0, 0.0));
    const float saturation = static_cast<float>(bounded(settings.saturation, -1.0, 2.0, 0.0));
    const float exposure = static_cast<float>(bounded(settings.exposure, -4.0, 4.0, 0.0));
    const float temperature = static_cast<float>(bounded(settings.temperature, -1.0, 1.0, 0.0));
    const float tint = static_cast<float>(bounded(settings.tint, -1.0, 1.0, 0.0));
    const float hue = static_cast<float>(bounded(settings.hue, -180.0, 180.0, 0.0));
    const float gamma = static_cast<float>(bounded(settings.gamma, 0.1, 3.0, 1.0));

    if (brightness == 0.0f && contrast == 0.0f && saturation == 0.0f && exposure == 0.0f &&
        temperature == 0.0f && tint == 0.0f && hue == 0.0f && gamma == 1.0f) return;

    const size_t pixelCount = static_cast<size_t>(w) * static_cast<size_t>(h);
    const float exposureMultiplier = std::pow(2.0f, exposure);
    const float saturationFactor = 1.0f + saturation;
    const float inverseGamma = 1.0f / gamma;
    const bool rotateHue = std::abs(hue) > 0.001f;
    const float hueRadians = hue * 0.017453292519943295f;
    const float cosineHue = std::cos(hueRadians);
    const float sineHue = std::sin(hueRadians);

    for (size_t i = 0; i < pixelCount; ++i) {
        const size_t index = i * 4;
        float r = pixels[index + 0] / 255.0f;
        float g = pixels[index + 1] / 255.0f;
        float b = pixels[index + 2] / 255.0f;

        r = r * exposureMultiplier + brightness;
        g = g * exposureMultiplier + brightness;
        b = b * exposureMultiplier + brightness;

        r = (r - 0.5f) * (1.0f + contrast) + 0.5f;
        g = (g - 0.5f) * (1.0f + contrast) + 0.5f;
        b = (b - 0.5f) * (1.0f + contrast) + 0.5f;

        r *= 1.0f + temperature * 0.1f;
        g *= 1.0f + tint * 0.1f;
        b *= 1.0f - temperature * 0.1f;

        const float luma = 0.2126f * r + 0.7152f * g + 0.0722f * b;
        r = luma + (r - luma) * saturationFactor;
        g = luma + (g - luma) * saturationFactor;
        b = luma + (b - luma) * saturationFactor;

        if (rotateHue) {
            const float u = -0.14713f * r - 0.28886f * g + 0.436f * b;
            const float v = 0.615f * r - 0.51499f * g - 0.10001f * b;
            const float rotatedU = u * cosineHue - v * sineHue;
            const float rotatedV = u * sineHue + v * cosineHue;
            r = luma + 1.13983f * rotatedV;
            g = luma - 0.39465f * rotatedU - 0.58060f * rotatedV;
            b = luma + 2.03211f * rotatedU;
        }

        if (std::abs(gamma - 1.0f) > 0.001f) {
            r = std::pow(std::max(r, 0.0f), inverseGamma);
            g = std::pow(std::max(g, 0.0f), inverseGamma);
            b = std::pow(std::max(b, 0.0f), inverseGamma);
        }

        pixels[index + 0] = static_cast<uint8_t>(std::lround(std::clamp(r, 0.0f, 1.0f) * 255.0f));
        pixels[index + 1] = static_cast<uint8_t>(std::lround(std::clamp(g, 0.0f, 1.0f) * 255.0f));
        pixels[index + 2] = static_cast<uint8_t>(std::lround(std::clamp(b, 0.0f, 1.0f) * 255.0f));
    }
}

void Compositor::applyVignette(
    uint8_t* pixels,
    int32_t w,
    int32_t h,
    double amount,
    double softness,
    double roundness
) {
    if (!pixels || w <= 0 || h <= 0 || !std::isfinite(amount) || amount <= 0.001) return;

    const double cx = static_cast<double>(w) * 0.5;
    const double cy = static_cast<double>(h) * 0.5;
    const double maxDist = std::max(std::sqrt(cx * cx + cy * cy), 1.0);
    const double amt = std::clamp(amount, 0.0, 1.0);
    const double soft = std::clamp(std::isfinite(softness) ? softness : 0.55, 0.01, 1.0);
    const double round = std::clamp(std::isfinite(roundness) ? roundness : 1.0, 0.0, 1.0);

    for (int32_t y = 0; y < h; ++y) {
        const double dy = (static_cast<double>(y) - cy) * (1.0 + (1.0 - round));
        for (int32_t x = 0; x < w; ++x) {
            const double dx = static_cast<double>(x) - cx;
            const double dist = std::sqrt(dx * dx + dy * dy) / maxDist;
            const double falloff = std::clamp((dist - (1.0 - soft)) / soft, 0.0, 1.0);
            const double factor = 1.0 - falloff * amt;

            size_t idx = (y * w + x) * 4;
            pixels[idx + 0] = static_cast<uint8_t>(std::lround(pixels[idx + 0] * factor));
            pixels[idx + 1] = static_cast<uint8_t>(std::lround(pixels[idx + 1] * factor));
            pixels[idx + 2] = static_cast<uint8_t>(std::lround(pixels[idx + 2] * factor));
        }
    }
}

void Compositor::applyGaussianBlur(uint8_t* pixels, int32_t w, int32_t h, double radius) {
    applyGaussianBlur(pixels, w, h, radius, radius);
}

void Compositor::applyGaussianBlur(
    uint8_t* pixels,
    int32_t w,
    int32_t h,
    double sigmaX,
    double sigmaY
) {
    if (!pixels || w <= 0 || h <= 0 || !std::isfinite(sigmaX) || !std::isfinite(sigmaY)) return;
    sigmaX = std::max(0.0, sigmaX);
    sigmaY = std::max(0.0, sigmaY);
    if (std::max(sigmaX, sigmaY) < 0.001) return;

    const size_t width = static_cast<size_t>(w);
    const size_t height = static_cast<size_t>(h);
    if (width > std::numeric_limits<size_t>::max() / 4 / height) return;
    const size_t byteCount = width * height * 4;

    const auto passes = BlurEffect::buildGaussianBlurPasses(
        static_cast<float>(sigmaX), static_cast<float>(sigmaY));
    std::vector<uint8_t> current(pixels, pixels + byteCount);
    std::vector<uint8_t> next(byteCount);

    for (const auto& pass : passes) {
        const float sigma = pass.sigma;
        if (sigma < 0.001f) continue;

        const int radius = std::min(40, static_cast<int>(std::ceil(sigma * 3.0f)));
        if (radius <= 0) continue;

        const auto weights = BlurEffect::compute1DGaussianKernel(sigma, radius);
        const float weightSum = std::accumulate(weights.begin(), weights.end(), 0.0f);
        if (weightSum <= 0.0f) continue;

        const bool horizontal = pass.direction.first != 0.0f;
        const float axis = horizontal ? pass.direction.first : pass.direction.second;
        const float step = pass.step * axis;
        const uint8_t* source = current.data();
        uint8_t* destination = next.data();

        for (int32_t y = 0; y < h; ++y) {
            for (int32_t x = 0; x < w; ++x) {
                float colorSum[4]{};
                for (int tap = -radius; tap <= radius; ++tap) {
                    // WGSL converts the floating sample offset to i32, which truncates toward zero.
                    const int offset = static_cast<int>(static_cast<float>(tap) * step);
                    const int32_t sampleX = horizontal ? std::clamp(x + offset, 0, w - 1) : x;
                    const int32_t sampleY = horizontal ? y : std::clamp(y + offset, 0, h - 1);
                    const size_t sampleIndex =
                        (static_cast<size_t>(sampleY) * width + static_cast<size_t>(sampleX)) * 4;
                    const float weight = weights[static_cast<size_t>(tap + radius)];
                    for (size_t channel = 0; channel < 4; ++channel) {
                        colorSum[channel] += static_cast<float>(source[sampleIndex + channel]) * weight;
                    }
                }

                const size_t outputIndex = (static_cast<size_t>(y) * width + static_cast<size_t>(x)) * 4;
                for (size_t channel = 0; channel < 4; ++channel) {
                    // WebGPU stores rgba8unorm after each pass; quantize each CPU pass likewise.
                    const long value = std::lround(colorSum[channel] / weightSum);
                    destination[outputIndex + channel] = static_cast<uint8_t>(std::clamp(value, 0L, 255L));
                }
            }
        }
        current.swap(next);
    }

    std::memcpy(pixels, current.data(), byteCount);
}

void Compositor::applySharpen(uint8_t* pixels, int32_t w, int32_t h, double amount) {
    if (!pixels || w <= 0 || h <= 0 || !std::isfinite(amount) || amount <= 0.0) return;

    const float strength = static_cast<float>(std::clamp(amount, 0.0, 2.0));
    if (strength <= 0.0f) return;

    const size_t rowSize = static_cast<size_t>(w) * 4;
    std::vector<uint8_t> previousRow(rowSize);
    std::vector<uint8_t> currentRow(rowSize);
    std::vector<uint8_t> nextRow(rowSize);
    std::copy_n(pixels, rowSize, previousRow.begin());
    std::copy_n(pixels, rowSize, currentRow.begin());
    std::copy_n(pixels + (h > 1 ? rowSize : 0), rowSize, nextRow.begin());

    for (int32_t y = 0; y < h; ++y) {
        for (int32_t x = 0; x < w; ++x) {
            const size_t index = static_cast<size_t>(x) * 4;
            const size_t leftIndex = static_cast<size_t>(std::max(0, x - 1)) * 4;
            const size_t rightIndex = static_cast<size_t>(std::min(w - 1, x + 1)) * 4;
            for (size_t channel = 0; channel < 3; ++channel) {
                const float center = currentRow[index + channel] / 255.0f;
                const float neighborMean = (
                    currentRow[leftIndex + channel] / 255.0f +
                    currentRow[rightIndex + channel] / 255.0f +
                    previousRow[index + channel] / 255.0f +
                    nextRow[index + channel] / 255.0f) * 0.25f;
                const float sharpened = std::clamp(
                    center + strength * (center - neighborMean), 0.0f, 1.0f);
                pixels[static_cast<size_t>(y) * rowSize + index + channel] =
                    static_cast<uint8_t>(std::lround(sharpened * 255.0f));
            }
        }

        if (y + 1 < h) {
            previousRow.swap(currentRow);
            currentRow.swap(nextRow);
            const int32_t sourceRow = y + 2 < h ? y + 2 : y + 1;
            std::copy_n(pixels + static_cast<size_t>(sourceRow) * rowSize, rowSize, nextRow.begin());
        }
    }
}

void Compositor::applyChromaKey(
    uint8_t* pixels,
    int32_t w,
    int32_t h,
    uint8_t keyR,
    uint8_t keyG,
    uint8_t keyB,
    double threshold,
    double smoothness,
    double spill
) {
    if (!pixels || w <= 0 || h <= 0) return;
    size_t total = w * h;

    float kR = keyR / 255.0f;
    float kG = keyG / 255.0f;
    float kB = keyB / 255.0f;
    float thresh = std::clamp(static_cast<float>(threshold), 0.01f, 1.0f);
    float smooth = std::max(0.001f, static_cast<float>(smoothness));
    float spillAmount = std::clamp(static_cast<float>(spill), 0.0f, 1.0f);

    for (size_t i = 0; i < total; ++i) {
        float r = pixels[i * 4 + 0] / 255.0f;
        float g = pixels[i * 4 + 1] / 255.0f;
        float b = pixels[i * 4 + 2] / 255.0f;

        float dist = std::sqrt((r - kR) * (r - kR) + (g - kG) * (g - kG) + (b - kB) * (b - kB));
        float mask = std::clamp((dist - thresh) / smooth, 0.0f, 1.0f);

        if (spillAmount > 0.0f && mask < 1.0f) {
            const float excess = std::max(0.0f, g - std::max(r, b));
            g -= excess * spillAmount * (1.0f - mask);
            pixels[i * 4 + 1] = static_cast<uint8_t>(std::clamp(g * 255.0f, 0.0f, 255.0f));
        }
        pixels[i * 4 + 3] = static_cast<uint8_t>(pixels[i * 4 + 3] * mask);
    }
}

void Compositor::applyGrayscale(uint8_t* pixels, int32_t w, int32_t h) {
    if (!pixels || w <= 0 || h <= 0) return;
    size_t total = w * h;
    for (size_t i = 0; i < total; ++i) {
        uint8_t r = pixels[i * 4 + 0];
        uint8_t g = pixels[i * 4 + 1];
        uint8_t b = pixels[i * 4 + 2];
        uint8_t gray = static_cast<uint8_t>(0.299f * r + 0.587f * g + 0.114f * b);
        pixels[i * 4 + 0] = gray;
        pixels[i * 4 + 1] = gray;
        pixels[i * 4 + 2] = gray;
    }
}

void Compositor::applyExtendedColorGrading(
    uint8_t* pixels,
    int32_t w,
    int32_t h,
    double brightness,
    double contrast,
    double saturation,
    double exposure,
    double temperature,
    double tint,
    double gamma
) {
    if (!pixels || w <= 0 || h <= 0) return;
    size_t total = static_cast<size_t>(w) * h;

    float bright = static_cast<float>(brightness);
    float cont = static_cast<float>(contrast + 1.0);
    float sat = static_cast<float>(saturation + 1.0);
    float expMult = static_cast<float>(std::pow(2.0, exposure));
    float temp = static_cast<float>(temperature);
    float tnt = static_cast<float>(tint);
    float invGamma = (gamma > 0.001) ? static_cast<float>(1.0 / gamma) : 1.0f;

    for (size_t i = 0; i < total; ++i) {
        float r = (pixels[i * 4 + 0] / 255.0f) * expMult;
        float g = (pixels[i * 4 + 1] / 255.0f) * expMult;
        float b = (pixels[i * 4 + 2] / 255.0f) * expMult;

        // Temperature & Tint
        r += temp * 0.1f + tnt * 0.05f;
        g -= tnt * 0.1f;
        b -= temp * 0.1f - tnt * 0.05f;

        // Brightness & Contrast
        r = (r - 0.5f) * cont + 0.5f + bright;
        g = (g - 0.5f) * cont + 0.5f + bright;
        b = (b - 0.5f) * cont + 0.5f + bright;

        // Saturation
        float gray = 0.299f * r + 0.587f * g + 0.114f * b;
        r = gray + (r - gray) * sat;
        g = gray + (g - gray) * sat;
        b = gray + (g - gray) * sat;

        // Gamma correction
        if (invGamma != 1.0f) {
            r = std::pow(std::max(0.0f, r), invGamma);
            g = std::pow(std::max(0.0f, g), invGamma);
            b = std::pow(std::max(0.0f, b), invGamma);
        }

        pixels[i * 4 + 0] = static_cast<uint8_t>(std::clamp(r * 255.0f, 0.0f, 255.0f));
        pixels[i * 4 + 1] = static_cast<uint8_t>(std::clamp(g * 255.0f, 0.0f, 255.0f));
        pixels[i * 4 + 2] = static_cast<uint8_t>(std::clamp(b * 255.0f, 0.0f, 255.0f));
    }
}

void Compositor::applyInvert(uint8_t* pixels, int32_t w, int32_t h) {
    if (!pixels || w <= 0 || h <= 0) return;
    size_t total = static_cast<size_t>(w) * h;
    for (size_t i = 0; i < total; ++i) {
        pixels[i * 4 + 0] = 255 - pixels[i * 4 + 0];
        pixels[i * 4 + 1] = 255 - pixels[i * 4 + 1];
        pixels[i * 4 + 2] = 255 - pixels[i * 4 + 2];
    }
}

void Compositor::applySepia(uint8_t* pixels, int32_t w, int32_t h, double amount) {
    if (!pixels || w <= 0 || h <= 0) return;
    size_t total = static_cast<size_t>(w) * h;
    float amt = static_cast<float>(std::clamp(amount, 0.0, 1.0));
    float invAmt = 1.0f - amt;

    for (size_t i = 0; i < total; ++i) {
        float r = pixels[i * 4 + 0];
        float g = pixels[i * 4 + 1];
        float b = pixels[i * 4 + 2];

        float sepiaR = std::min(255.0f, 0.393f * r + 0.769f * g + 0.189f * b);
        float sepiaG = std::min(255.0f, 0.349f * r + 0.686f * g + 0.168f * b);
        float sepiaB = std::min(255.0f, 0.272f * r + 0.534f * g + 0.131f * b);

        pixels[i * 4 + 0] = static_cast<uint8_t>(r * invAmt + sepiaR * amt);
        pixels[i * 4 + 1] = static_cast<uint8_t>(g * invAmt + sepiaG * amt);
        pixels[i * 4 + 2] = static_cast<uint8_t>(b * invAmt + sepiaB * amt);
    }
}

} // namespace catchim::render
