/*
 * SPDX-License-Identifier: MIT
 */

#include "view/chips/jellyfin_view.h"

#include "viewmodel/alice_viewmodel.h"

#include <algorithm>
#include <cstdio>
#include <string>

namespace view {
namespace {

using viewmodel::chips::JellyfinChip;
using viewmodel::chips::kMediaListRows;
using viewmodel::chips::media_list_first;

constexpr ChipTheme kJfTheme{0x3a1a5e, 0x0d0618, 0x1a0d2e, 0xaa5cc3, 0xe0b8ff};
constexpr uint32_t kSel = 0xaa5cc3;
constexpr uint32_t kText = 0xe8dcff;
// Same dense list as RETRO's library: seven rows, 15px apart.
constexpr int kRowTop = 18;
constexpr int kRowStep = 15;
constexpr int kRowH = 14;

std::string episode_label(const JellyfinChip::Item& item) {
    char head[24];
    std::snprintf(head, sizeof(head), "%02d ", item.index);
    return head + item.name;
}

} // namespace

JellyfinView::JellyfinView(lv_obj_t* root, const AliceFonts& fonts, const std::filesystem::path& art_dir,
                           const ImageAsset& icon_check)
    : fonts_(fonts), check_(icon_check) {
    frame_ = make_chip_frame(root, kJfTheme, fonts_);
    load_png(art_dir / "icon-play.png", play_);
    body_ = layer(frame_.body, 0, 0, 320, 139);

    // Persistent Playing screen (on the device the player covers the panel).
    playing_ = layer(frame_.body, 0, 0, 320, 139);
    set_visible(playing_, false);
    lv_obj_t* video = box(playing_, 0, 0, 320, 112, 0x2a6fd0);
    set_gradient(video, 0x0d2a66);
    play_msg_ = text(video, "", fonts_.small, kWhite, 0, 0);
    lv_obj_align(play_msg_, LV_ALIGN_CENTER, 0, -10);
    play_info_ = text(video, "", fonts_.small, 0xbfe0ff, 0, 0);
    lv_obj_align(play_info_, LV_ALIGN_CENTER, 0, 8);
    play_name_ = text(video, "", fonts_.small, 0xbfe0ff, 0, 0);
    lv_obj_align(play_name_, LV_ALIGN_TOP_MID, 0, 6);

    lv_obj_t* track = box(playing_, 10, 118, 300, 4, 0x5a4a7a);
    lv_obj_set_style_radius(track, 2, 0);
    play_bar_ = box(playing_, 10, 118, 1, 4, kSel);
    lv_obj_set_style_radius(play_bar_, 2, 0);
    play_pos_ = text(playing_, "", fonts_.small, kWhite, 10, 124);
    play_total_ = text(playing_, "", fonts_.small, kWhite, 0, 124);
    lv_obj_align(play_total_, LV_ALIGN_TOP_RIGHT, -10, 124);
}

JellyfinView::~JellyfinView() {
    if (frame_.screen && lv_is_initialized()) {
        lv_obj_delete(frame_.screen);
    }
}

void JellyfinView::render(const viewmodel::ChipModule& chip) {
    const auto& jf = static_cast<const JellyfinChip&>(chip);
    const bool is_playing = jf.view() == JellyfinChip::View::Playing;
    set_visible(body_, !is_playing);
    set_visible(playing_, is_playing);
    if (is_playing) {
        render_playing(jf);
        return;
    }
    playing_rendered_ = false;
    lv_obj_clean(body_);
    lv_obj_set_style_text_color(frame_.tag, lv_color_hex(kJfTheme.text), 0);
    switch (jf.view()) {
    case JellyfinChip::View::Loading:
    case JellyfinChip::View::Error: {
        lv_label_set_text(frame_.title, "JELLYFIN");
        lv_label_set_text(frame_.tag, jf.view() == JellyfinChip::View::Error ? "offline" : "...");
        lv_obj_t* msg = text(body_, jf.status(), fonts_.small,
                             jf.view() == JellyfinChip::View::Error ? kRed : kText, 0, 0);
        lv_label_set_long_mode(msg, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(msg, 290);
        lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(msg, LV_ALIGN_CENTER, 0, 0);
        lv_label_set_text(frame_.footer, jf.view() == JellyfinChip::View::Error ? "[↵]retry [ESC]back" : "[ESC]back");
        break;
    }
    case JellyfinChip::View::Library: render_library(jf); break;
    case JellyfinChip::View::Episodes: render_episodes(jf); break;
    case JellyfinChip::View::Resume: render_resume(jf); break;
    case JellyfinChip::View::Playing: break;
    }
    lv_obj_align(frame_.tag, LV_ALIGN_TOP_RIGHT, -6, 2);
}

void JellyfinView::render_library(const JellyfinChip& jf) {
    const bool shows = jf.kind() == JellyfinChip::Kind::Shows;
    lv_label_set_text(frame_.title, shows ? "JELLYFIN · TV SHOWS" : "JELLYFIN · MOVIES");
    lv_label_set_text_fmt(frame_.tag, "%zu %s", jf.library_total(), shows ? "shows" : "movies");
    lv_label_set_text(frame_.footer, shows ? "[↑↓]pick [←→]pg [↵]open [/]find [TAB]movies" : "[↑↓]pick [←→]pg [↵]play [/]find [TAB]shows");

    const auto& items = jf.library();
    if (items.empty()) {
        text(body_, jf.search().empty() ? "Nothing here yet." : "No match for \"" + jf.search() + "\"", fonts_.small,
             kText, 8, 40);
    }
    const size_t sel = std::min(jf.selected(), items.empty() ? 0 : items.size() - 1);
    const size_t first = media_list_first(items.size(), sel, kMediaListRows);
    for (size_t i = first; i < items.size() && i < first + kMediaListRows; ++i) {
        const auto* item = items[i];
        const int y = kRowTop + static_cast<int>(i - first) * kRowStep;
        const bool selected = i == sel;
        tap_target(body_, 4, y, 312, kRowH, static_cast<int>(i) - static_cast<int>(sel), false);
        if (selected) {
            lv_obj_t* hl = box(body_, 4, y, 312, kRowH, kSel);
            lv_obj_set_style_radius(hl, 3, 0);
        }
        // Right-aligned meta: the season count for a show, else the year.
        std::string meta;
        if (shows && item->child_count) meta = std::to_string(item->child_count) + (item->child_count == 1 ? " season" : " seasons");
        else if (item->year) meta = std::to_string(item->year);
        text(body_, clip_cols(item->name, meta.empty() ? 40 : 30), fonts_.small, selected ? kWhite : kText, 8, y + 1);
        if (!meta.empty()) {
            lv_obj_t* at = text(body_, meta, fonts_.small, kGold, 0, y + 1);
            lv_obj_align(at, LV_ALIGN_TOP_RIGHT, -8, y + 1);
        }
    }
    if (jf.searching() || !jf.search().empty()) {
        text(body_, "/ " + jf.search() + (jf.searching() ? "_" : ""), fonts_.small, kGold, 6, 126);
    } else if (!items.empty()) {
        text(body_, std::to_string(sel + 1) + "/" + std::to_string(items.size()), fonts_.small, kJfTheme.edge, 6, 126);
    }
}

void JellyfinView::render_episodes(const JellyfinChip& jf) {
    const auto* series = jf.series();
    lv_label_set_text(frame_.title, clip_cols(series ? series->name : "", 28).c_str());
    const auto& seasons = jf.seasons();
    lv_label_set_text(frame_.tag, jf.season() < seasons.size() ? clip_cols(seasons[jf.season()].name, 12).c_str() : "");
    lv_label_set_text(frame_.footer, "[↑↓]pick [←→]pg [TAB]szn [↵]play [ESC]back");

    const auto& eps = jf.episodes();
    if (eps.empty()) {
        text(body_, jf.status().empty() ? "No episodes." : jf.status(), fonts_.small, kText, 8, 6);
        return;
    }
    const size_t first = media_list_first(eps.size(), jf.episode(), kMediaListRows);
    for (size_t i = first; i < eps.size() && i < first + kMediaListRows; ++i) {
        const int y = kRowTop + static_cast<int>(i - first) * kRowStep;
        const bool selected = i == jf.episode();
        tap_target(body_, 4, y, 312, kRowH, static_cast<int>(i) - static_cast<int>(jf.episode()), false);
        if (selected) {
            lv_obj_t* hl = box(body_, 4, y, 312, kRowH, kSel);
            lv_obj_set_style_radius(hl, 3, 0);
        }
        if (eps[i].played) image(body_, check_, 9, y + 4);
        const bool partial = eps[i].position_ticks > 0;
        text(body_, clip_cols(episode_label(eps[i]), partial ? 34 : 41), fonts_.small, selected ? kWhite : kText, 19, y + 1);
        if (partial) {
            lv_obj_t* at = text(body_, JellyfinChip::clock_text(eps[i].position_ticks), fonts_.small, kGold, 0, y + 1);
            lv_obj_align(at, LV_ALIGN_TOP_RIGHT, -8, y + 1);
        }
    }
}

void JellyfinView::render_resume(const JellyfinChip& jf) {
    lv_label_set_text(frame_.title, "RESUME?");
    lv_label_set_text(frame_.tag, "");
    lv_label_set_text(frame_.footer, "progress syncs with every Jellyfin app");
    const auto& item = jf.playing();
    std::string heading = item.name;
    if (item.type == "Episode" && jf.series()) {
        heading = jf.series()->name + " · S" + std::to_string(item.season) + "·E" + std::to_string(item.index);
    }
    text(body_, clip_cols(heading, 42), fonts_.small, kWhite, 12, 16);
    lv_obj_t* lead = text(body_, "You stopped at ", fonts_.small, kText, 12, 34);
    lv_obj_update_layout(lead);
    text(body_, JellyfinChip::clock_text(item.position_ticks), fonts_.small, kGold, 12 + lv_obj_get_width(lead), 34);
    if (item.runtime_ticks > 0) {
        text(body_, "of " + JellyfinChip::clock_text(item.runtime_ticks), fonts_.small, kText, 12, 50);
    }
    const auto button = [&](const char* label, int x, bool selected, bool icon) {
        lv_obj_t* b = box(body_, x, 72, 0, 18, selected ? kSel : kJfTheme.bg_bottom);
        lv_obj_set_size(b, LV_SIZE_CONTENT, 18);
        lv_obj_set_style_pad_left(b, icon ? 15 : 6, 0);
        lv_obj_set_style_pad_right(b, 6, 0);
        set_border(b, 1, selected ? kWhite : kSel);
        lv_obj_set_style_radius(b, 3, 0);
        lv_obj_t* t = text(b, label, fonts_.small, kWhite, 0, 0);
        lv_obj_align(t, LV_ALIGN_LEFT_MID, 0, 0);
        if (icon) {
            lv_obj_t* img = image(b, play_, 0, 0);
            if (img) {
                lv_obj_add_flag(img, LV_OBJ_FLAG_IGNORE_LAYOUT);
                lv_obj_set_pos(img, -10, 4);
            }
        }
        lv_obj_update_layout(b);
        return x + lv_obj_get_width(b) + 8;
    };
    const int x = button("Resume", 12, jf.resume_choice(), true);
    button("Start over", x, !jf.resume_choice(), false);
}

void JellyfinView::render_playing(const JellyfinChip& jf) {
    const auto& item = jf.playing();
    const std::string title = item.type == "Episode"
                                  ? ("S" + std::to_string(item.season) + "·E" + std::to_string(item.index))
                                  : clip_cols(item.name, 24);
    const char* tag = jf.has_player() ? (jf.paused() ? "paused" : "360p→PET") : "STUB";
    if (!playing_rendered_) {
        lv_obj_set_style_text_color(frame_.tag, lv_color_hex(kJfTheme.text), 0);
        lv_label_set_text(frame_.footer, "[SPACE]pause [←→]±10s [↑↓]vol [ESC]stop");
    }
    if (!playing_rendered_ || play_title_ != title) {
        play_title_ = title;
        lv_label_set_text(frame_.title, play_title_.c_str());
    }
    if (!playing_rendered_ || play_tag_ != tag) {
        play_tag_ = tag;
        lv_label_set_text(frame_.tag, tag);
        lv_obj_align(frame_.tag, LV_ALIGN_TOP_RIGHT, -6, 2);
    }

    const char* msg = jf.has_player() ? "playing on the PET panel" : "(video plays here on the PET)";
    if (!playing_rendered_ || play_msg_text_ != msg) {
        play_msg_text_ = msg;
        lv_label_set_text(play_msg_, msg);
        lv_obj_align(play_msg_, LV_ALIGN_CENTER, 0, -10);
    }
    const std::string info = clip_cols(jf.stream_info(), 44);
    if (!playing_rendered_ || play_info_text_ != info) {
        play_info_text_ = info;
        lv_label_set_text(play_info_, play_info_text_.c_str());
        lv_obj_align(play_info_, LV_ALIGN_CENTER, 0, 8);
    }
    const std::string name = clip_cols(item.name, 44);
    if (!playing_rendered_ || play_name_text_ != name) {
        play_name_text_ = name;
        lv_label_set_text(play_name_, play_name_text_.c_str());
        lv_obj_align(play_name_, LV_ALIGN_TOP_MID, 0, 6);
    }

    const long long runtime = std::max(1LL, item.runtime_ticks);
    const int fill = std::max(1, static_cast<int>(std::clamp(jf.position_ticks() * 300 / runtime, 0LL, 300LL)));
    if (!playing_rendered_ || play_fill_ != fill) {
        play_fill_ = fill;
        lv_obj_set_width(play_bar_, fill);
    }
    const std::string pos = JellyfinChip::clock_text(jf.position_ticks());
    if (!playing_rendered_ || play_pos_text_ != pos) {
        play_pos_text_ = pos;
        lv_label_set_text(play_pos_, play_pos_text_.c_str());
    }
    const std::string total = JellyfinChip::clock_text(item.runtime_ticks);
    if (!playing_rendered_ || play_total_text_ != total) {
        play_total_text_ = total;
        lv_label_set_text(play_total_, play_total_text_.c_str());
        lv_obj_align(play_total_, LV_ALIGN_TOP_RIGHT, -10, 124);
    }
    playing_rendered_ = true;
}

} // namespace view
