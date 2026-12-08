/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "view/alice_view.h"
#include "viewmodel/chips/jellyfin_chip.h"

#include <filesystem>
#include <string>

namespace view {

// JELLYFIN screens from mockups/media.html: 1 library, 2 episodes, 3 playing, 4 resume.
class JellyfinView : public ChipView {
public:
    JellyfinView(lv_obj_t* root, const AliceFonts& fonts, const std::filesystem::path& art_dir,
                 const ImageAsset& icon_check);
    ~JellyfinView() override;
    lv_obj_t* screen() const override { return frame_.screen; }
    void render(const viewmodel::ChipModule& chip) override;

private:
    void render_library(const viewmodel::chips::JellyfinChip& jf);
    void render_episodes(const viewmodel::chips::JellyfinChip& jf);
    void render_resume(const viewmodel::chips::JellyfinChip& jf);
    void render_playing(const viewmodel::chips::JellyfinChip& jf);

    AliceFonts fonts_;
    ChipFrame frame_;
    const ImageAsset& check_;
    ImageAsset play_{};
    lv_obj_t* body_{nullptr};

    // Persistent widgets for Playing view so ticks update progress/time in place.
    lv_obj_t* playing_{nullptr};
    lv_obj_t* play_msg_{nullptr};
    lv_obj_t* play_info_{nullptr};
    lv_obj_t* play_name_{nullptr};
    lv_obj_t* play_bar_{nullptr};
    lv_obj_t* play_pos_{nullptr};
    lv_obj_t* play_total_{nullptr};

    bool playing_rendered_{false};
    std::string play_title_;
    std::string play_tag_;
    std::string play_msg_text_;
    std::string play_info_text_;
    std::string play_name_text_;
    std::string play_pos_text_;
    std::string play_total_text_;
    int play_fill_{-1};
};

} // namespace view
