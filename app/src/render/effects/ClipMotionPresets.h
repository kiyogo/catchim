#pragma once

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace catchim::render {

struct ClipMotionPreset {
    std::string name;
    std::string description;
    std::string slot;
    std::string type;
};

struct ClipMotionPresetGroup {
    std::string name;
    std::vector<ClipMotionPreset> presets;
};

inline const std::vector<ClipMotionPresetGroup>& clipMotionPresetGroups() {
    static const std::vector<ClipMotionPresetGroup> groups = [] {
        std::vector<ClipMotionPresetGroup> groups = {
        {"VÀO CLIP", {
            {"Fade In", "Hiện dần từ trong suốt", "in", "fade"},
            {"Zoom In", "Phóng to khi xuất hiện", "in", "zoom"},
            {"Slide From Left", "Trượt vào từ trái", "in", "slide_left"},
            {"Slide From Right", "Trượt vào từ phải", "in", "slide_right"},
            {"Slide From Top", "Trượt vào từ trên", "in", "slide_top"},
            {"Slide From Bottom", "Trượt vào từ dưới", "in", "slide_bottom"},
            {"Spin In", "Xoay và phóng vào khung hình", "in", "spin"},
            {"Bounce In", "Bật nảy vào vị trí", "in", "bounce"},
            {"Drop In", "Rơi từ trên xuống vị trí", "in", "drop_in"},
            {"Pop In", "Nảy phóng nhanh vào khung hình", "in", "pop_in"},
            {"Elastic In", "Co giãn đàn hồi khi xuất hiện", "in", "elastic_in"},
            {"Flip In X", "Lật ngang mở rộng vào khung hình", "in", "flip_in_x"},
            {"Flip In Y", "Lật dọc mở rộng vào khung hình", "in", "flip_in_y"},
            {"Tilt In", "Nghiêng nhẹ rồi trở về vị trí", "in", "tilt_in"},
            {"Whip In Left", "Lướt nhanh từ trái và hãm lại", "in", "whip_left"},
            {"Whip In Right", "Lướt nhanh từ phải và hãm lại", "in", "whip_right"},
            {"Wipe From Left", "Mở khung từ trái sang phải", "in", "wipe_left"},
            {"Wipe From Right", "Mở khung từ phải sang trái", "in", "wipe_right"},
            {"Wipe From Top", "Mở khung từ trên xuống dưới", "in", "wipe_down"},
            {"Wipe From Bottom", "Mở khung từ dưới lên trên", "in", "wipe_up"},
            {"Iris Reveal", "Mở rộng khung tròn từ tâm", "in", "iris"},
            {"Diamond Reveal", "Mở rộng khung hình thoi từ tâm", "in", "diamond"},
            {"Center Split", "Mở từ giữa ra hai cạnh", "in", "center_split"},
            {"Vertical Blinds", "Hiện dần qua các dải rèm dọc", "in", "blinds"}
        }},
        {"RA KHỎI CLIP", {
            {"Fade Out", "Mờ dần trước khi kết thúc", "out", "fade"},
            {"Zoom Out", "Thu nhỏ khi biến mất", "out", "zoom_out"},
            {"Slide To Left", "Trượt ra phía trái", "out", "slide_left"},
            {"Slide To Right", "Trượt ra phía phải", "out", "slide_right"},
            {"Slide To Top", "Trượt ra phía trên", "out", "slide_top"},
            {"Slide To Bottom", "Trượt ra phía dưới", "out", "slide_bottom"},
            {"Spin Out", "Xoay và thu nhỏ khi rời khung", "out", "spin"},
            {"Bounce Out", "Bật khỏi vị trí trước khi rời khung", "out", "bounce"},
            {"Drop Out", "Rơi xuống khỏi khung hình", "out", "drop_out"},
            {"Pop Out", "Thu nhỏ bật nhanh khỏi khung hình", "out", "pop_out"},
            {"Elastic Out", "Co giãn đàn hồi rồi biến mất", "out", "elastic_out"},
            {"Flip Out X", "Lật ngang thu hẹp khỏi khung", "out", "flip_out_x"},
            {"Flip Out Y", "Lật dọc thu hẹp khỏi khung", "out", "flip_out_y"},
            {"Tilt Out", "Nghiêng nhẹ khi rời vị trí", "out", "tilt_out"},
            {"Whip Out Left", "Lướt nhanh khỏi khung về bên trái", "out", "whip_left"},
            {"Whip Out Right", "Lướt nhanh khỏi khung về bên phải", "out", "whip_right"},
            {"Wipe To Left", "Khép khung về bên trái", "out", "wipe_left"},
            {"Wipe To Right", "Khép khung về bên phải", "out", "wipe_right"},
            {"Wipe To Top", "Khép khung về phía trên", "out", "wipe_up"},
            {"Wipe To Bottom", "Khép khung về phía dưới", "out", "wipe_down"},
            {"Iris Close", "Thu khung tròn về tâm", "out", "iris"},
            {"Diamond Close", "Thu khung hình thoi về tâm", "out", "diamond"},
            {"Center Close", "Khép từ hai cạnh vào giữa", "out", "center_split"},
            {"Vertical Blinds Close", "Khép khung qua các dải rèm dọc", "out", "blinds"}
        }},
        {"LẶP TRONG CLIP", {
            {"Pulse", "Nhịp sáng lặp nhẹ", "loop", "pulse"},
            {"Zoom Pulse", "Phóng to thu nhỏ liên tục", "loop", "zoom_pulse"},
            {"Shake", "Rung nhẹ liên tục", "loop", "shake"},
            {"Blink", "Nhấp nháy theo nhịp", "loop", "blink"},
            {"Rotate", "Xoay đều trong suốt clip", "loop", "rotate_loop"},
            {"Float", "Lơ lửng lên xuống nhẹ", "loop", "float"},
            {"Sway", "Đung đưa nhẹ quanh tâm", "loop", "sway"},
            {"Heartbeat", "Phóng theo nhịp tim", "loop", "heartbeat"},
            {"Flicker", "Ánh sáng chập chờn", "loop", "flicker"},
            {"Pendulum", "Đung đưa như con lắc", "loop", "pendulum"},
            {"Drift", "Trôi nhẹ theo chiều ngang", "loop", "drift"},
            {"Breathe", "Co giãn nhẹ theo nhịp thở", "loop", "breathe"},
            {"Wobble", "Lắc nghiêng và co giãn", "loop", "wobble"},
            {"Bounce", "Nảy lên liên tục", "loop", "bounce_loop"},
            {"Jitter", "Rung nhanh ở biên độ rất nhỏ", "loop", "jitter"},
            {"Orbit", "Trôi theo quỹ đạo tròn nhỏ", "loop", "orbit"},
            {"Squash", "Co ngang và dọc luân phiên", "loop", "squash"},
            {"Flash", "Chớp sáng theo chu kỳ", "loop", "flash"},
            {"Spin Pulse", "Xoay và co giãn theo nhịp", "loop", "spin_pulse"}
        }},
        {"CHUYỂN GIỮA HAI CLIP", {
            {"Cross Dissolve", "Hòa trộn hai clip đang chồng lên nhau", "between", "cross_dissolve"},
            {"Wipe Left", "Clip mới mở dần từ trái sang phải", "between", "wipe_left"},
            {"Wipe Right", "Clip mới mở dần từ phải sang trái", "between", "wipe_right"},
            {"Wipe Down", "Clip mới mở dần từ trên xuống dưới", "between", "wipe_down"},
            {"Wipe Up", "Clip mới mở dần từ dưới lên trên", "between", "wipe_up"},
            {"Iris Reveal", "Clip mới mở rộng từ tâm theo hình tròn", "between", "iris"},
            {"Diamond Reveal", "Clip mới mở rộng từ tâm theo hình thoi", "between", "diamond"},
            {"Fade Through Black", "Chuyển qua một nhịp tối rồi hiện clip mới", "between", "fade_black"},
            {"Fade Through White", "Chuyển qua một nhịp sáng rồi hiện clip mới", "between", "fade_white"},
            {"Slide From Left", "Clip mới trượt vào từ trái trên clip cũ", "between", "slide_left"},
            {"Slide From Right", "Clip mới trượt vào từ phải trên clip cũ", "between", "slide_right"},
            {"Zoom In", "Clip mới phóng từ tâm trong khi clip cũ lộ phía dưới", "between", "zoom_in"},
            {"Zoom Out", "Clip mới thu phóng từ ngoài khung vào vị trí", "between", "zoom_out"},
            {"Push Up", "Clip mới đẩy clip cũ lên trên", "between", "push_up"},
            {"Push Down", "Clip mới đẩy clip cũ xuống dưới", "between", "push_down"},
            {"Center Split", "Clip mới mở từ đường giữa ra hai cạnh", "between", "center_split"},
            {"Vertical Blinds", "Clip mới hiện qua các dải rèm dọc", "between", "blinds"}
        }}};

        const std::vector<std::pair<std::string, std::string>> curves = {
            {"ease_in_out_cubic", "Tăng giảm hai đầu"},
            {"ease_in", "Tăng tốc"},
            {"ease_out", "Giảm tốc"},
            {"ease_out_cubic", "Giảm tốc mềm"}
        };
        const std::vector<std::pair<std::string, std::string>> curvesWithLinear = {
            {"linear", "Tuyến tính"},
            {"ease_in", "Tăng tốc"},
            {"ease_out", "Giảm tốc"},
            {"ease_out_cubic", "Giảm tốc mềm"}
        };
        const auto appendCurveVariants = [&curves, &curvesWithLinear](
            std::vector<ClipMotionPreset>& target, const std::vector<ClipMotionPreset>& bases) {
            for (const auto& base : bases) {
                const auto& availableCurves = base.slot == "between" ? curves : curvesWithLinear;
                for (const auto& [curve, curveName] : availableCurves) {
                    auto variant = base;
                    variant.name += " · " + curveName;
                    variant.description += " Đường cong " + curveName + ".";
                    variant.type += "@" + curve;
                    target.push_back(std::move(variant));
                }
            }
        };

        const auto copyBases = [](const std::vector<ClipMotionPreset>& source,
                                  const std::vector<std::string>& types) {
            std::vector<ClipMotionPreset> bases;
            for (const auto& type : types) {
                const auto found = std::find_if(source.begin(), source.end(), [&type](const auto& preset) {
                    return preset.type == type;
                });
                if (found != source.end()) bases.push_back(*found);
            }
            return bases;
        };

        const auto inBases = copyBases(groups[0].presets, {
            "fade", "zoom", "slide_left", "slide_right", "slide_top", "slide_bottom",
            "spin", "bounce", "drop_in", "pop_in", "elastic_in", "flip_in_x", "flip_in_y",
            "tilt_in", "whip_left", "whip_right", "wipe_left", "wipe_right", "wipe_down",
            "wipe_up", "iris", "diamond", "center_split", "blinds"});
        const auto outBases = copyBases(groups[1].presets, {
            "fade", "zoom_out", "slide_left", "slide_right", "slide_top", "slide_bottom",
            "spin", "bounce", "drop_out", "pop_out", "elastic_out", "flip_out_x", "flip_out_y",
            "tilt_out", "whip_left", "whip_right", "wipe_left", "wipe_right", "wipe_up",
            "wipe_down", "iris", "diamond", "center_split", "blinds"});
        appendCurveVariants(groups[0].presets, inBases);
        appendCurveVariants(groups[1].presets, outBases);

        const auto loopBases = groups[2].presets;
        for (const auto& base : loopBases) {
            for (const auto& [shape, shapeName] : std::vector<std::pair<std::string, std::string>>{
                     {"triangle", "Tam giác"}, {"square", "Vuông"}, {"soft", "Mềm"}}) {
                auto variant = base;
                variant.name += " · Nhịp " + shapeName;
                variant.description += " Dạng sóng " + shapeName + " cho nhịp lặp.";
                variant.type += "@" + shape;
                groups[2].presets.push_back(std::move(variant));
            }
        }

        const auto betweenBases = groups[3].presets;
        appendCurveVariants(groups[3].presets, betweenBases);
        return groups;
    }();
    return groups;
}

} // namespace catchim::render
