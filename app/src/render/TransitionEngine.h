#pragma once

#include "Transform.h"
#include <cstdint>
#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace catchim::render {

enum class TransitionType {
    Crossfade,
    FadeToBlack,
    FadeToWhite,
    SlideLeft,
    SlideRight,
    WipeLeft,
    WipeRight,
    ZoomIn
};

class TransitionEngine {
public:
    static std::string_view baseType(std::string_view type) noexcept;
    static double progressForType(std::string_view type, double progress) noexcept;

    static void blend(
        uint8_t* dst,
        const uint8_t* frameA,
        const uint8_t* frameB,
        int32_t w,
        int32_t h,
        TransitionType type,
        double progress
    ) noexcept;

    static void applyIncomingClipTransform(
        Transform& transform,
        const std::string& type,
        double progress,
        double canvasWidth,
        double outputScaleX
    ) noexcept;

    static void applyClipInMotion(
        Transform& transform,
        const std::string& type,
        double progress,
        double canvasWidth,
        double canvasHeight,
        double outputScaleX,
        double outputScaleY,
        double& wipeProgress,
        bool& wipeFromRight,
        int* wipeMode = nullptr
    ) noexcept;

    static void applyClipOutMotion(
        Transform& transform,
        const std::string& type,
        double progress,
        double canvasWidth,
        double canvasHeight,
        double outputScaleX,
        double outputScaleY,
        double& wipeProgress,
        bool& wipeFromRight,
        int* wipeMode = nullptr
    ) noexcept;

    static void applyClipLoopMotion(
        Transform& transform,
        const std::string& type,
        double clipElapsed,
        double period,
        double outputScaleX,
        double outputScaleY
    ) noexcept;

    static void applyWipeMask(
        std::vector<uint8_t>& rgbaPixels,
        int32_t width,
        int32_t height,
        double progress,
        bool revealFromRight
    ) noexcept;

    // Modes: 0 left-to-right, 1 right-to-left, 2 top-to-bottom,
    // 3 bottom-to-top, 4 circular iris, 5 diamond iris, 6 center split,
    // 7 vertical blinds.
    static void applyWipeMask(
        std::vector<uint8_t>& rgbaPixels,
        int32_t width,
        int32_t height,
        double progress,
        int wipeMode
    ) noexcept;

    static void applyFadeFromColor(
        std::vector<uint8_t>& rgbaPixels,
        double progress,
        bool fromWhite
    ) noexcept;

    // Fade the outgoing layer to a solid color, then reveal the incoming layer
    // from that color. Returns the opacity for the incoming layer.
    static double applyFadeThroughColorTransition(
        std::vector<uint8_t>& rgbaPixels,
        double progress,
        bool throughWhite
    ) noexcept;
};

} // namespace catchim::render
