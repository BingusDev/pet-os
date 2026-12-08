/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "view/alice_view.h"
#include "viewmodel/chips/voice_chip.h"

#include <array>
#include <filesystem>
#include <string>

namespace view {

// VOICE screens from mockups/comms.html: 1 push-to-talk, 2 Alice answers.
class VoiceView : public ChipView {
public:
    VoiceView(lv_obj_t* root, const AliceFonts& fonts, const std::filesystem::path& art_dir);
    ~VoiceView() override;
    lv_obj_t* screen() const override { return frame_.screen; }
    void render(const viewmodel::ChipModule& chip) override;

private:
    AliceFonts fonts_;
    ChipFrame frame_;
    ImageAsset alice_{};
    ImageAsset mic_{};
    lv_obj_t* mic_icon_{nullptr};
    lv_obj_t* alice_img_{nullptr};
    lv_obj_t* wave_{nullptr};
    std::array<lv_obj_t*, viewmodel::chips::VoiceChip::kWaveBars> bars_{};
    lv_obj_t* status_{nullptr};
    lv_obj_t* hint_{nullptr};
    lv_obj_t* you_{nullptr};
    lv_obj_t* bubble_{nullptr};
    lv_obj_t* bubble_text_{nullptr};
    lv_obj_t* page_tag_{nullptr};

    // Diff cache so 12.5 Hz ticks only touch LVGL properties that changed.
    bool rendered_{false};
    bool bars_rendered_{false};
    bool cached_answer_{false};
    bool cached_live_{false};
    bool cached_you_visible_{false};
    bool cached_bubble_error_{false};
    bool bubble_rendered_{false};
    std::string cached_tag_;
    std::string cached_status_;
    std::string cached_hint_;
    std::string cached_footer_;
    std::string cached_you_;
    std::string cached_bubble_;
    size_t cached_page_{0};
    size_t cached_pages_{0};
    std::array<int, viewmodel::chips::VoiceChip::kWaveBars> bar_h_{};
};

} // namespace view
