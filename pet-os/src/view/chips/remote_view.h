/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "view/alice_view.h"
#include "viewmodel/chips/remote_chip.h"

#include <cstdint>
#include <string>

namespace view {

// REMOTE screens from mockups/tools.html: 1 devices, 2 remote pad, 3 learn mode, 4 macros.
class RemoteView : public ChipView {
public:
    RemoteView(lv_obj_t* root, const AliceFonts& fonts);
    ~RemoteView() override;
    lv_obj_t* screen() const override { return frame_.screen; }
    void render(const viewmodel::ChipModule& chip) override;

private:
    using RemoteChip = viewmodel::chips::RemoteChip;
    void render_devices(const RemoteChip& remote);
    void render_name(const RemoteChip& remote);
    void render_pad(const RemoteChip& remote);
    void render_learn(const RemoteChip& remote);
    void render_macros(const RemoteChip& remote);
    void render_macro_run(const RemoteChip& remote);
    int wrapped(const std::string& value, uint32_t color, int x, int y, int width);
    void row(const std::string& left, const std::string& right, int y, bool selected, uint32_t color);

    AliceFonts fonts_;
    ChipFrame frame_;
    lv_obj_t* body_{nullptr};

    // Persistent widgets for Learn mode so 10 Hz animation only shifts stripes.
    lv_obj_t* learn_{nullptr};
    lv_obj_t* learn_button_{nullptr};
    lv_obj_t* learn_stripes_listening_{nullptr};
    lv_obj_t* learn_stripes_captured_{nullptr};
    lv_obj_t* learn_detail_{nullptr};
    lv_obj_t* learn_next_{nullptr};

    bool learn_rendered_{false};
    std::string learn_title_;
    std::string learn_tag_;
    uint32_t learn_tag_color_{0};
    std::string learn_footer_;
    size_t learn_button_idx_{RemoteChip::kButtonCount};
    RemoteChip::LearnState learn_state_{RemoteChip::LearnState::Listening};
    int learn_shift_{-1};
    std::string learn_detail_text_;
    uint32_t learn_detail_color_{0};
    std::string learn_next_text_;
};

} // namespace view
