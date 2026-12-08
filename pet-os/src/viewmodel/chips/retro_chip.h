/*
 * SPDX-License-Identifier: MIT
 */

#pragma once

#include "model/pet_config.h"
#include "viewmodel/chip_module.h"
#include "viewmodel/chips/list_nav.h"

#include <sys/types.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

namespace viewmodel::chips {

// RETRO (chip 006), mockups/media.html RETRO screens 1-4:
//   Library (system tabs + game carousel) -> game details -> playing.
// Games come from a RomM server ([romm] url + token, REST API). A game is
// downloaded to [retro] dir once ("Keep offline", or on first Play) and run
// with [retro] player (RetroArch by default) using the libretro core set for
// its platform. While the emulator runs it owns the panel; quitting it brings
// the PET back.
// Save sync ([retro] sync_saves): before a game starts, a newer save on RomM
// (GET /api/saves?rom_id=) is pulled into [retro] dir/<platform>/saves/; after
// the emulator quits, a save it changed is uploaded (POST /api/saves, field
// saveFile, overwrite=true), so it carries on from any RomM-synced device.
class RetroChip : public ChipModule {
public:
    enum class View { Loading, Library, Details, Downloading, Playing, Error };

    struct Platform {
        int id{0};  // 0 = ALL
        std::string slug;
        std::string label;  // "GBA"
        int rom_count{0};
    };
    struct Save {
        int id{0};
        std::string file_name;
        std::string updated_at;  // ISO 8601 from RomM
        long long updated{0};    // unix seconds
    };
    struct Game {
        int id{0};
        std::string name;
        std::string file;  // fs_name on the server
        std::string platform;  // slug
        long long size{0};
        int year{0};
    };

    explicit RetroChip(model::PetConfig config);
    ~RetroChip() override;

    const char* id() const override { return "retro"; }
    void enter() override;
    void leave() override { stop_game(); }
    bool handle_key(Key key) override;
    void handle_char(const std::string& utf8) override;
    void tick(uint32_t elapsed_ms) override;
    bool keep_awake() const override {
        return view_ == View::Loading || view_ == View::Downloading || view_ == View::Playing;
    }
    bool wants_text() const override { return true; }  // O / search letters
    bool owns_display() const override { return view_ == View::Playing && player_ > 0; }

    View view() const { return view_; }
    const std::string& status() const { return status_; }
    const std::vector<Platform>& platforms() const { return platforms_; }
    size_t platform() const { return platform_; }
    // Games of the current tab, filtered by the search text (cached until the list or search changes).
    const std::vector<const Game*>& games() const;
    // Library rows that fit on the panel at once.
    static constexpr size_t kListRows = kMediaListRows;
    // The first row shown so `selected` stays in a `rows`-high window of `count` games.
    static size_t list_first(size_t count, size_t selected, size_t rows);
    size_t selected() const { return selected_; }
    const Game* game() const;
    bool searching() const { return searching_; }
    const std::string& search() const { return search_; }
    bool details_play() const { return details_play_; }
    bool downloaded(const Game& game) const;
    // "1:1 pixel-perfect" / "scaled 76%" for a platform on the 320x170 panel.
    static std::string fit_text(const std::string& platform_slug);
    static std::string short_label(const std::string& platform_slug, const std::string& fallback);
    static std::string size_text(long long bytes);
    // "synced 2 days ago" / "none yet" / ...; `good` = shown green.
    std::string save_text(bool& good) const;
    // ISO 8601 ("2026-11-15T10:20:30.123+00:00" / "...Z") -> unix seconds, 0 if unparsable.
    static long long parse_iso_time(const std::string& text);
    static std::string ago_text(long long then, long long now);
    // The save RetroArch writes for `game` ([retro] dir/<platform>/saves/<rom name>.srm).
    std::string local_save_path(const Game& game) const;
    static std::vector<Save> parse_saves(const std::string& json);
    // Picks the save to sync: same file name as ours, else the newest.
    static const Save* pick_save(const std::vector<Save>& saves, const std::string& file_name);
    // False when the PET's clock can't be right (never set, or behind a RomM save's
    // stamp): "newest wins" would then pick the wrong side, so sync is paused.
    static bool clock_trusted(const std::vector<Save>& saves, long long now);
    // A server-supplied name made safe for a path component or a quoted header value:
    // no separators, "..", quotes, or control bytes; `fallback` when nothing is left.
    static std::string safe_name(const std::string& raw, const std::string& fallback);
    static std::string multipart_body(const std::string& boundary, const std::string& field,
                                      const std::string& file_name, const std::string& bytes);

    // Results from the RomM API (called from tick(); public for snapshots and tests).
    struct Result {
        enum class What { Platforms, Games, Download, Saves, SaveDown, SaveUp, Error } what{What::Error};
        std::vector<Platform> platforms;
        std::vector<Game> games;
        std::vector<Save> saves;
        int total{-1};   // Games: RomM's total for the tab (-1 = unknown)
        int offset{0};   // Games: where this page starts
        int rom_id{0};
        Game game{};     // Saves (then_push): snapshot of the played game
        std::string text;
        size_t generation{0};
        bool then_push{false};  // Saves: the check made after a play whose launch didn't know RomM's saves
    };
    void on_result(Result result);
    static std::vector<Platform> parse_platforms(const std::string& json);
    // Keeps only the [retro] systems= platforms, in that order (all of them when empty).
    static std::vector<Platform> filter_platforms(std::vector<Platform> platforms,
                                                  const std::vector<std::string>& allowed);
    static bool slug_matches(const std::string& slug, const std::string& wanted);
    // A game title for a card: wrapped at spaces into at most `lines` lines of `cols`
    // characters ('\n' between), "..." only at the very end when it doesn't fit.
    static std::string wrap_title(const std::string& title, size_t cols, size_t lines);
    static std::vector<Game> parse_games(const std::string& json);
    // One page of GET /api/roms in server order (order_by=name); `total` gets RomM's count.
    static std::vector<Game> parse_games_page(const std::string& json, int& total);
    // Lightweight list URL: no char/id index, filter values or file lists (RomM 5.4).
    static std::string games_url(const std::string& base, int platform_id, int offset, int limit);
    // Puts a page fetched at `offset` in place in `games`, dropping stale duplicates;
    // entries past it (from the cache) stay until their own page replaces them.
    static void merge_page(std::vector<Game>& games, int offset, std::vector<Game> page);
    // The lean on-disk copy of a tab's first games (~/.cache/pet-os/retro-<tab>.json).
    static std::string cache_json(int total, const std::vector<Game>& games, size_t max_games);
    static std::vector<Game> parse_cache(const std::string& json, int& total);
    static std::string platforms_cache_json(const std::vector<Platform>& platforms);
    void set_cache_dir(std::string dir) { cache_dir_ = std::move(dir); }
    int total_games() const { return total_; }
    bool loading_more() const { return loading_more_; }
    bool has_more() const { return next_offset_ < total_; }
    // Games one Left/Right (a page) moves by.
    static constexpr size_t kPageStep = kMediaPageStep;

private:
    void load_platforms();
    void load_games();
    void fetch_page(int offset);
    void maybe_load_more();
    std::string cache_path(const std::string& tab) const;
    std::string current_tab() const;
    void download(const Game& game, bool then_play);
    void cancel_download();
    void play(const Game& game);
    // Jacked in: opens RomM's web player for the game in the PC's browser
    // (through the PET's relay, which adds the RomM token) instead of RetroArch.
    void play_on_pc(const Game& game);
    void stop_game();
    void upload_save_if_changed();
    void start(const Game& game);  // pull a newer save if any, then play
    void fetch_saves(const Game& game);
    void pull_save(const Game& game, const Save& save);
    void push_save(const Game& game);
    bool sync_paused(const Game& game) const;
    std::string local_path(const Game& game) const;
    std::vector<std::string> headers() const;

    model::PetConfig config_;
    std::string base_;
    std::string dir_;
    View view_{View::Loading};
    std::string status_;
    std::vector<Platform> platforms_;
    size_t platform_{0};
    std::vector<Game> games_;
    mutable std::vector<const Game*> shown_;  // games() cache
    mutable std::string shown_search_;
    mutable size_t shown_size_{0};
    mutable const Game* shown_data_{nullptr};
    mutable bool shown_valid_{false};
    size_t selected_{0};
    bool searching_{false};
    std::string search_;
    bool details_play_{true};
    bool loaded_{false};
    bool play_after_download_{false};
    int downloading_id_{0};
    Game downloading_game_{};
    Game detail_game_{};
    size_t generation_{0};
    size_t list_generation_{0};  // game-list pages; separate so a download doesn't orphan them
    std::shared_ptr<std::atomic<bool>> download_cancel_;
    std::string cache_dir_;
    int total_{0};
    int next_offset_{0};
    bool loading_more_{false};
    bool more_failed_{false};
    bool from_cache_{false};

    pid_t player_{-1};
    uint32_t play_ms_{0};
    int playing_id_{0};
    Game playing_game_{};
    std::string pc_playing_item_;

    // Save sync for the game on the details screen.
    int saves_rom_{0};
    bool saves_known_{false};
    bool saves_checking_{false};
    bool saves_failed_{false};
    std::vector<Save> saves_;
    long long launch_save_mtime_{0};
    // False when a game started before RomM's save list was known (the check was
    // still running or failed): its save is only uploaded after a fresh check
    // shows RomM has nothing newer than what the PET started from.
    bool launch_saves_known_{true};
    int start_pending_rom_{0};  // ENTER came while the save check ran: start when it answers
    void check_then_push(const Game& game);
    int play_local_rom_{0};  // RomM's newer save didn't download; the next ENTER plays the PET's
    std::string save_status_;

    Mailbox<Result> results_;
};

} // namespace viewmodel::chips
