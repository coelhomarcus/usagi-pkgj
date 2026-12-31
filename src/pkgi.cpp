#include "pkgi.hpp"

extern "C"
{
#include "style.h"
}
#include "bgdl.hpp"
#include "comppackdb.hpp"
#include "config.hpp"
#include "configeditor.hpp"
#include "customhandler.hpp"
#include "db.hpp"
#include "dialog.hpp"
#include "download.hpp"
#include "downloader.hpp"
#include "gameview.hpp"
#include "gridview.hpp"
#include "regionflag.hpp"
#include "imgui.hpp"
#include "install.hpp"
#include "logviewer.hpp"
#include "menu.hpp"
#include "browserview.hpp"
#include "update.hpp"
#include "utils.hpp"
#include "vitahttp.hpp"
#include "zrif.hpp"
#include "psm.hpp"
#include "file.hpp"

#ifndef PKGI_SIMULATOR
#include <vita2d.h>
#endif

#ifdef PKGI_SIMULATOR
#include <SDL2/SDL.h>
extern SDL_Texture* sim_create_font_texture(const uint32_t* px, int w, int h);
#endif

#include <fmt/format.h>

#include <deque>
#include <memory>
#include <set>
#include <cctype>
#include <utility>
#include <vector>

#ifndef PKGI_SIMULATOR
#include <psp2common/npdrm.h>
#include <psp2/io/stat.h>
#endif

#include <cstddef>
#include <cstring>

namespace
{
typedef enum
{
    StateError,
    StateRefreshing,
    StateBrowse,
    StateMain,
} State;

State state = StateBrowse;
Mode mode = ModeGames;

uint32_t first_item;
uint32_t selected_item;

int search_active;

Config config;
Config config_temp;

int font_height;
int avail_height;
int bottom_y;

char search_text[256];
char error_state[256];

std::vector<DbItem *> selected_items; 

// used for multiple things actually
Mutex refresh_mutex("refresh_mutex");
std::string current_action;
std::unique_ptr<TitleDatabase> db;
std::unique_ptr<CompPackDatabase> comppack_db_games;
std::unique_ptr<CompPackDatabase> comppack_db_updates;

std::set<std::string> installed_games;
std::set<std::string> installed_themes;

std::unique_ptr<GameView> gameview;
std::unique_ptr<ConfigEditor> config_editor;
std::unique_ptr<LogViewer> log_viewer;
std::unique_ptr<BrowseView> browse_view;
bool need_refresh = true;
bool runtime_install_queued = false;
std::string content_to_refresh;
void pkgi_reload();

struct PendingLiveAreaInstall
{
    int type;
    std::string title;
    std::string url;
    std::vector<uint8_t> rif;
};

std::deque<PendingLiveAreaInstall> pending_livearea_installs;
int pending_livearea_delay_frames = 0;

bool pkgi_overlay_is_open()
{
    return gameview || config_editor || log_viewer;
}

Type mode_to_type(Mode mode)
{
    switch (mode)
    {
    case ModeGames:
        return Game;
    case ModeDlcs:
        return Dlc;
    case ModePsmGames:
        return PsmGame;
    case ModePsxGames:
        return PsxGame;
    case ModePspGames:
        return PspGame;
    case ModePspDlcs:
        return PspDlc;
    case ModeDemos:
    case ModeThemes:
        throw formatEx<std::runtime_error>(
                "unsupported mode {}", static_cast<int>(mode));
    }
    throw formatEx<std::runtime_error>(
            "unknown mode {}", static_cast<int>(mode));
}

BgdlType mode_to_bgdl_type(Mode mode)
{
    switch (mode)
    {
    case ModePspGames:
    case ModePsxGames:
    case ModePspDlcs:
        return BgdlTypePsp;
    case ModePsmGames:
        return BgdlTypePsm;
    case ModeGames:
    case ModeDemos:
        return BgdlTypeGame;
    case ModeDlcs:
        return BgdlTypeDlc;
    case ModeThemes:
        return BgdlTypeTheme;
    default:
        throw formatEx<std::runtime_error>(
                "unsupported bgdl mode {}", static_cast<int>(mode));
    }
}

void configure_db(TitleDatabase* db, const char* search, const Config* config)
{
    try
    {
        db->reload(
                mode,
                mode == ModeGames || mode == ModeDlcs
                        ? config->filter
                        : config->filter & ~DbFilterInstalled,
                config->sort,
                config->order,
                search ? search : "",
                installed_games);
    }
    catch (const std::exception& e)
    {
        snprintf(
                error_state,
                sizeof(error_state),
                "can't reload list: %s",
                e.what());
        pkgi_dialog_error(error_state);
    }
}

std::string const& pkgi_get_url_from_mode(Mode mode)
{
    switch (mode)
    {
    case ModeGames:
        return config.games_url;
    case ModeDlcs:
        return config.dlcs_url;
    case ModeDemos:
        return config.demos_url;
    case ModeThemes:
        return config.themes_url;
    case ModePsmGames:
        return config.psm_games_url;
    case ModePspGames:
        return config.psp_games_url;
    case ModePspDlcs:
        return config.psp_dlcs_url;
    case ModePsxGames:
        return config.psx_games_url;
    }
    throw std::runtime_error(
            fmt::format("unknown mode: {}", static_cast<int>(mode)));
}

void pkgi_refresh_thread(void)
{
    LOG("Checking for app updates");
    try
    {
        auto mode_count = ModeCount + (config.comppack_url.empty() ? 0 : 2);

        ScopeProcessLock lock;
        for (int i = 0; i < ModeCount; ++i)
        {
            const auto mode = static_cast<Mode>(i);
            auto const url = pkgi_get_url_from_mode(mode);
            if (url.empty())
                continue;
            {
                std::lock_guard<Mutex> lock(refresh_mutex);
                current_action = fmt::format(
                        "Refreshing {} [{}/{}]",
                        pkgi_mode_to_string(mode),
                        i + 1,
                        mode_count);
            }
            auto const http = std::make_unique<VitaHttp>();
            db->update(mode, http.get(), url);
        }
        if (!config.comppack_url.empty())
        {
            {
                std::lock_guard<Mutex> lock(refresh_mutex);
                current_action = fmt::format(
                        "Refreshing games compatibility packs [{}/{}]",
                        mode_count - 1,
                        mode_count);
            }
            {
                auto const http = std::make_unique<VitaHttp>();
                comppack_db_games->update(
                        http.get(), config.comppack_url + "entries.txt");
            }
            {
                std::lock_guard<Mutex> lock(refresh_mutex);
                current_action = fmt::format(
                        "Refreshing updates compatibility packs [{}/{}]",
                        mode_count,
                        mode_count);
            }
            {
                auto const http = std::make_unique<VitaHttp>();
                comppack_db_updates->update(
                        http.get(), config.comppack_url + "entries_patch.txt");
            }
        }
        first_item = 0;
        selected_item = 0;
        configure_db(db.get(), search_active ? search_text : NULL, &config);
    }
    catch (const std::exception& e)
    {
        snprintf(
                error_state,
                sizeof(error_state),
                "can't get list: %s",
                e.what());
        pkgi_dialog_error(error_state);
    }
    state = StateMain;
}

const char* pkgi_get_mode_partition()
{
    return mode == ModePspGames || mode == ModePspDlcs || mode == ModePsxGames
                   ? config.install_psp_psx_location.c_str()
                   : "ux0:";
}

// Modes the cover-art grid view (pkgi_do_main_grid) supports — everything
// else always uses the plain-text list regardless of config.grid_view.
bool pkgi_grid_supported_mode(Mode m)
{
    return m == ModeGames || m == ModePspGames || m == ModePsxGames;
}

void pkgi_refresh_installed_packages()
{
    auto games = pkgi_get_installed_games();
    installed_games.clear();
    installed_games.insert(
            std::make_move_iterator(games.begin()),
            std::make_move_iterator(games.end()));

    auto themes = pkgi_get_installed_themes();
    installed_themes.clear();
    installed_themes.insert(
            std::make_move_iterator(themes.begin()),
            std::make_move_iterator(themes.end()));
}

bool pkgi_is_installed(const char* titleid)
{
    return installed_games.find(titleid) != installed_games.end();
}

bool pkgi_theme_is_installed(std::string contentid)
{
    if (contentid.size() < 19)
        return false;

    contentid.erase(16, 3);
    contentid.erase(0, 7);
    return installed_themes.find(contentid) != installed_themes.end();
}

void do_download(Downloader& downloader, DbItem* item) {
    pkgi_start_download(downloader, *item);
    item->presence = PresenceUnknown;
}

void pkgi_install_package(Downloader& downloader, DbItem* item)
{
    if (item->presence == PresenceInstalled)
    {
        LOGF("[{}] {} - already installed", item->content, item->name);
        pkgi_dialog_question(
        fmt::format(
                "{} is already installed."
                "Would you like to redownload it?", 
                item->name)
                .c_str(),
        {{"Redownload.", [&downloader, item] { do_download(downloader, item); }},
         {"Dont Redownload.", [] {} }});
        return;
    }
    
    do_download(downloader, item);
}

void pkgi_friendly_size(char* text, uint32_t textlen, int64_t size)
{
    if (size <= 0)
    {
        text[0] = 0;
    }
    else if (size < 1000LL)
    {
        pkgi_snprintf(text, textlen, "%u " PKGI_UTF8_B, (uint32_t)size);
    }
    else if (size < 1000LL * 1000)
    {
        pkgi_snprintf(text, textlen, "%.2f " PKGI_UTF8_KB, size / 1000.f);
    }
    else if (size < 1000LL * 1000 * 1000)
    {
        pkgi_snprintf(
                text, textlen, "%.2f " PKGI_UTF8_MB, size / 1000.f / 1000.f);
    }
    else
    {
        pkgi_snprintf(
                text,
                textlen,
                "%.2f " PKGI_UTF8_GB,
                size / 1000.f / 1000.f / 1000.f);
    }
}

void pkgi_set_mode(Mode set_mode)
{
    mode = set_mode;
    pkgi_reload();
    first_item = 0;
    selected_item = 0;
}

void pkgi_refresh_list()
{
    state = StateRefreshing;
    pkgi_start_thread("refresh_thread", &pkgi_refresh_thread);
}

void pkgi_mark_all_items_unknown()
{
    if (!db)
        return;

    for (uint32_t i = 0; i < db->count(); ++i)
        db->get(i)->presence = PresenceUnknown;
}

// Opens GameView for the currently selected_item. Shared by the list view
// (pkgi_do_main) and the grid view (pkgi_do_main_grid) so cover-image and
// row-based navigation both end up at the exact same detail screen.
void pkgi_open_gameview_for_selected(Downloader& downloader)
{
    if (selected_item >= db->count())
        return;
    DbItem* item = db->get(selected_item);

    gameview = std::make_unique<GameView>(
            mode,
            &config,
            &downloader,
            item,
            mode == ModeGames ? comppack_db_games->get(item->titleid)
                               : std::optional<CompPackDatabase::Item>{},
            mode == ModeGames ? comppack_db_updates->get(item->titleid)
                               : std::optional<CompPackDatabase::Item>{});
}

// Opens the Triangle options menu. Shared by the list view (pkgi_do_main)
// and the grid view (pkgi_do_main_grid) so both start it identically.
void pkgi_open_options_menu()
{
    config_temp = config;
    int allow_refresh = !config.games_url.empty() << 0 |
                        !config.dlcs_url.empty() << 1 |
                        !config.demos_url.empty() << 6 |
                        !config.themes_url.empty() << 5 |
                        !config.psx_games_url.empty() << 2 |
                        !config.psp_games_url.empty() << 3 |
                        !config.psp_dlcs_url.empty() << 7 |
                        !config.psm_games_url.empty() << 4;
    pkgi_menu_start(search_active, &config, allow_refresh);
}

void pkgi_do_main(Downloader& downloader, pkgi_input* input)
{
    int col_titleid = 0;
    int col_region = col_titleid + pkgi_text_width("PCSE00000") +
                     PKGI_MAIN_COLUMN_PADDING;
    // Flag badges are drawn at a fixed 3:2 box matching the row's text
    // height, same ratio as the embedded assets/flags/*.png canvas, so no
    // per-flag aspect-ratio math is needed at draw time.
    int region_flag_h = font_height;
    int region_flag_w = region_flag_h * 3 / 2;
    int col_installed =
            col_region + region_flag_w + PKGI_MAIN_COLUMN_PADDING;
    int col_name = col_installed + pkgi_text_width(PKGI_UTF8_INSTALLED) +
                   PKGI_MAIN_COLUMN_PADDING;

    uint32_t db_count = db->count();

    if (input)
    {
        if (input->active & PKGI_BUTTON_UP)
        {
            if (selected_item == first_item && first_item > 0)
            {
                first_item--;
                selected_item = first_item;
            }
            else if (selected_item > 0)
            {
                selected_item--;
            }
            else if (selected_item == 0)
            {
                selected_item = db_count - 1;
                uint32_t max_items =
                        avail_height / (font_height + PKGI_MAIN_ROW_PADDING) -
                        1;
                first_item =
                        db_count > max_items ? db_count - max_items - 1 : 0;
            }
        }

        if (input->active & PKGI_BUTTON_DOWN)
        {
            uint32_t max_items =
                    avail_height / (font_height + PKGI_MAIN_ROW_PADDING) - 1;
            if (selected_item == db_count - 1)
            {
                selected_item = first_item = 0;
            }
            else if (selected_item == first_item + max_items)
            {
                first_item++;
                selected_item++;
            }
            else
            {
                selected_item++;
            }
        }

        if (input->active & PKGI_BUTTON_LEFT)
        {
            uint32_t max_items =
                    avail_height / (font_height + PKGI_MAIN_ROW_PADDING) - 1;
            if (first_item < max_items)
            {
                first_item = 0;
            }
            else
            {
                first_item -= max_items;
            }
            if (selected_item < max_items)
            {
                selected_item = 0;
            }
            else
            {
                selected_item -= max_items;
            }
        }

        if (input->pressed & PKGI_BUTTON_LT)
        {
            if (db_count != 0)
            {
                if (selected_item >= db_count)
                    selected_item = 0;

                bool present[PKGI_GROUP_COUNT] = {};
                for (uint32_t i = 0; i < db_count; ++i)
                    present[pkgi_name_group(db->get(i)->name)] = true;

                int current_group = pkgi_name_group(db->get(selected_item)->name);
                int group = pkgi_next_group(current_group, present, false);
                if (group != current_group || !present[current_group])
                {
                    selected_item = pkgi_first_item_with_group(group);
                    uint32_t max_items =
                            avail_height / (font_height + PKGI_MAIN_ROW_PADDING) - 1;
                    if (selected_item < first_item)
                        first_item = selected_item;
                    else if (selected_item > first_item + max_items)
                        first_item = selected_item > max_items
                                         ? selected_item - max_items
                                         : 0;
                    pkgi_set_group_overlay(group);
                }
            }
        }

        if (input->active & PKGI_BUTTON_RIGHT)
        {
            uint32_t max_items =
                    avail_height / (font_height + PKGI_MAIN_ROW_PADDING) - 1;
            if (first_item + max_items < db_count - 1)
            {
                first_item += max_items;
                selected_item += max_items;
                if (selected_item >= db_count)
                {
                    selected_item = db_count - 1;
                }
            }
        }

        if (input->pressed & PKGI_BUTTON_RT)
        {
            if (db_count != 0)
            {
                if (selected_item >= db_count)
                    selected_item = 0;

                bool present[PKGI_GROUP_COUNT] = {};
                for (uint32_t i = 0; i < db_count; ++i)
                    present[pkgi_name_group(db->get(i)->name)] = true;

                int current_group = pkgi_name_group(db->get(selected_item)->name);
                int group = pkgi_next_group(current_group, present, true);
                if (group != current_group || !present[current_group])
                {
                    selected_item = pkgi_first_item_with_group(group);
                    uint32_t max_items =
                            avail_height / (font_height + PKGI_MAIN_ROW_PADDING) - 1;
                    if (selected_item < first_item)
                        first_item = selected_item;
                    else if (selected_item > first_item + max_items)
                        first_item = selected_item > max_items
                                         ? selected_item - max_items
                                         : 0;
                    pkgi_set_group_overlay(group);
                }
            }
        }
    }

    int y = font_height + PKGI_MAIN_HLINE_EXTRA;
    int line_height = font_height + PKGI_MAIN_ROW_PADDING;
    for (uint32_t i = first_item; i < db_count; i++)
    {
        DbItem* item = db->get(i);

        uint32_t color = PKGI_COLOR_TEXT;

        const auto titleid = item->titleid.c_str();

        if (item->presence == PresenceUnknown)
        {
            switch (mode)
            {
            case ModeGames:
            case ModeDemos:
                if (pkgi_is_installed(titleid))
                    item->presence = PresenceInstalled;
                else if (downloader.is_in_queue(Game, item->content))
                    item->presence = PresenceInstalling;
                break;
            case ModePsmGames:
                if (pkgi_psm_is_installed(titleid))
                    item->presence = PresenceInstalled;
                else if (downloader.is_in_queue(PsmGame, item->content))
                    item->presence = PresenceInstalling;
                break;
            case ModePspDlcs:
                if (pkgi_psp_is_installed(
                            pkgi_get_mode_partition(), item->content.c_str()))
                    item->presence = PresenceGamePresent;
                else if (downloader.is_in_queue(PspGame, item->content))
                    item->presence = PresenceInstalling;
                break;
            case ModePspGames:
                if (pkgi_psp_is_installed(
                            pkgi_get_mode_partition(), item->content.c_str()))
                    item->presence = PresenceInstalled;
                else if (downloader.is_in_queue(PspGame, item->content))
                    item->presence = PresenceInstalling;
                break;
            case ModePsxGames:
                if (pkgi_psx_is_installed(
                            pkgi_get_mode_partition(), item->content.c_str()))
                    item->presence = PresenceInstalled;
                else if (downloader.is_in_queue(PsxGame, item->content))
                    item->presence = PresenceInstalling;
                break;
            case ModeDlcs:
                if (downloader.is_in_queue(Dlc, item->content))
                    item->presence = PresenceInstalling;
                else if (pkgi_dlc_is_installed(item->content.c_str()))
                    item->presence = PresenceInstalled;
                else if (pkgi_is_installed(titleid))
                    item->presence = PresenceGamePresent;
                break;
            case ModeThemes:
                if (pkgi_theme_is_installed(item->content))
                    item->presence = PresenceInstalled;
                else if (pkgi_is_installed(titleid))
                    item->presence = PresenceGamePresent;
                break;
            }

            if (item->presence == PresenceUnknown)
            {
                if (pkgi_is_incomplete(
                            pkgi_get_mode_partition(), item->content.c_str()))
                    item->presence = PresenceIncomplete;
                else
                    item->presence = PresenceMissing;
            }
        }

        char size_str[64];
        pkgi_friendly_size(size_str, sizeof(size_str), item->size);
        int sizew = pkgi_text_width(size_str);

        pkgi_clip_set(0, y, VITA_WIDTH, line_height);

        if (i == selected_item)
        {
            pkgi_draw_rect(
                    0,
                    y,
                    VITA_WIDTH,
                    font_height + PKGI_MAIN_ROW_PADDING - 1,
                    PKGI_COLOR_SELECTED_BACKGROUND);
        }

        pkgi_draw_text(col_titleid, y, color, titleid);
        const GameRegion item_region = pkgi_get_region(item->titleid);
        vita2d_texture* region_flag = pkgi_get_region_flag(item_region);
        if (region_flag)
        {
            pkgi_draw_texture_scaled(
                    region_flag,
                    col_region,
                    y,
                    region_flag_w,
                    region_flag_h);
        }
        else
        {
            // No single flag represents these — keep the text code.
            const char* region = item_region == RegionINT ? "INT" : "???";
            pkgi_draw_text(col_region, y, color, region);
        }
        if (item->presence == PresenceIncomplete)
        {
            pkgi_draw_text(col_installed, y, color, PKGI_UTF8_PARTIAL);
        }
        else if (item->presence == PresenceInstalled)
        {
            pkgi_draw_text(col_installed, y, color, PKGI_UTF8_INSTALLED);
        }
        else if (item->presence == PresenceGamePresent)
        {
            pkgi_draw_text(
                    col_installed,
                    y,
                    PKGI_COLOR_GAME_PRESENT,
                    PKGI_UTF8_INSTALLED);
        }
        else if (item->presence == PresenceInstalling)
        {
            pkgi_draw_text(col_installed, y, color, PKGI_UTF8_INSTALLING);
        }
        pkgi_draw_text(
                VITA_WIDTH - PKGI_MAIN_SCROLL_WIDTH - PKGI_MAIN_SCROLL_PADDING -
                        sizew,
                y,
                color,
                size_str);
        pkgi_clip_remove();

        pkgi_clip_set(
                col_name,
                y,
                VITA_WIDTH - PKGI_MAIN_SCROLL_WIDTH - PKGI_MAIN_SCROLL_PADDING -
                        PKGI_MAIN_COLUMN_PADDING - sizew - col_name,
                line_height);
        item->selected = std::find(selected_items.begin(), selected_items.end(), item) != selected_items.end();
        pkgi_draw_text(col_name, y,
                item->selected ? PKGI_COLOR_TEXT_SELECTED : PKGI_COLOR_TEXT,
                item->name.c_str());
        pkgi_clip_remove();

        y += font_height + PKGI_MAIN_ROW_PADDING;
        if (y > VITA_HEIGHT - (2 * font_height + PKGI_MAIN_HLINE_EXTRA))
        {
            break;
        }
        else if (
                y + font_height >
                VITA_HEIGHT - (2 * font_height + PKGI_MAIN_HLINE_EXTRA))
        {
            line_height =
                    (VITA_HEIGHT - (2 * font_height + PKGI_MAIN_HLINE_EXTRA)) -
                    (y + 1);
            if (line_height < PKGI_MAIN_ROW_PADDING)
            {
                break;
            }
        }
    }

    if (db_count == 0)
    {
        const char* text = "No items! Try to refresh.";

        int w = pkgi_text_width(text);
        pkgi_draw_text(
                (VITA_WIDTH - w) / 2, VITA_HEIGHT / 2, PKGI_COLOR_TEXT, text);
    }

    // scroll-bar
    if (db_count != 0)
    {
        uint32_t max_items =
                (avail_height + font_height + PKGI_MAIN_ROW_PADDING - 1) /
                        (font_height + PKGI_MAIN_ROW_PADDING) -
                1;
        if (max_items < db_count)
        {
            uint32_t min_height = PKGI_MAIN_SCROLL_MIN_HEIGHT;
            uint32_t height = max_items * avail_height / db_count;
            uint32_t start =
                    first_item *
                    (avail_height - (height < min_height ? min_height : 0)) /
                    db_count;
            height = max32(height, min_height);
            pkgi_draw_rect(
                    VITA_WIDTH - PKGI_MAIN_SCROLL_WIDTH - 1,
                    font_height + PKGI_MAIN_HLINE_EXTRA + start,
                    PKGI_MAIN_SCROLL_WIDTH,
                    height,
                    PKGI_COLOR_SCROLL_BAR);
        }
    }

    pkgi_draw_group_overlay();

    if (input && (input->pressed & pkgi_ok_button()))
    {
        input->pressed &= ~pkgi_ok_button();

        if (selected_item >= db->count())
            return;
        DbItem* item = db->get(selected_item);

        if (mode == ModeGames || mode == ModePspGames)
            pkgi_open_gameview_for_selected(downloader);
        else if (mode == ModeThemes || mode == ModeDemos)
        {
            pkgi_start_download(downloader, *item);
        }
        else if (mode == ModeDlcs)
        {
            if (selected_items.empty())
            {
                if (downloader.is_in_queue(mode_to_type(mode), item->content))
                {
                    downloader.remove_from_queue(mode_to_type(mode), item->content);
                    item->presence = PresenceUnknown;
                }
                else
                    pkgi_install_package(downloader, item);
            }
            else
            {
                for(size_t i = 0; i < selected_items.size(); i++)
                {
                    if (downloader.is_in_queue(mode_to_type(mode), selected_items[i]->content))
                    {
                        downloader.remove_from_queue(mode_to_type(mode), selected_items[i]->content);
                        selected_items[i]->content = PresenceUnknown;
                    }
                    else
                        pkgi_install_package(downloader, selected_items[i]);
                }
                selected_items.clear();
            }
                
        }
        else 
        {
            if (downloader.is_in_queue(mode_to_type(mode), item->content))
            {
                downloader.remove_from_queue(mode_to_type(mode), item->content);
                item->presence = PresenceUnknown;
            }
            else
                pkgi_install_package(downloader, item);
        }
    }
    else if (input && (input->pressed & PKGI_BUTTON_S))
    {
        if (mode == ModeDlcs)
        {
            input->pressed &= ~PKGI_BUTTON_S;
            DbItem* item = db->get(selected_item);
            if(std::find(selected_items.begin(), selected_items.end(), item) != selected_items.end())
            {
                selected_items.erase(std::find(selected_items.begin(),selected_items.end(), item));
            }
            else if(selected_items.size() < 32 - pkgi_list_dir_contents("ux0:bgdl/t").size())
            {
                selected_items.push_back(item);
            }
        }
    }
    else if (input && (input->pressed & PKGI_BUTTON_T))
    {
        input->pressed &= ~PKGI_BUTTON_T;
        pkgi_open_options_menu();
    }
}

void pkgi_do_refresh(void)
{
    std::string text;

    uint32_t updated;
    uint32_t total;
    db->get_update_status(&updated, &total);

    if (total == 0)
        text = fmt::format("{}...", current_action);
    else
        text = fmt::format("{}... {}%", current_action, updated * 100 / total);

    int w = pkgi_text_width(text.c_str());
    pkgi_draw_text(
            (VITA_WIDTH - w) / 2,
            VITA_HEIGHT / 2,
            PKGI_COLOR_TEXT,
            text.c_str());
}

void pkgi_do_head(void)
{
    const char* version = PKGI_VERSION;

    char title[256];
    pkgi_snprintf(title, sizeof(title), "Usagi PKGj v%s", version);
    pkgi_draw_text(0, 0, PKGI_COLOR_TEXT_HEAD, title);

    pkgi_draw_rect(
            0,
            font_height,
            VITA_WIDTH,
            PKGI_MAIN_HLINE_HEIGHT,
            PKGI_COLOR_HLINE);

    int rightw;
    if (pkgi_battery_present())
    {
        char battery[256];
        pkgi_snprintf(
                battery,
                sizeof(battery),
                "Battery: %u%%",
                pkgi_bettery_get_level());

        uint32_t color;
        if (pkgi_battery_is_low())
        {
            color = PKGI_COLOR_BATTERY_LOW;
        }
        else if (pkgi_battery_is_charging())
        {
            color = PKGI_COLOR_BATTERY_CHARGING;
        }
        else
        {
            color = PKGI_COLOR_TEXT_HEAD;
        }

        rightw = pkgi_text_width(battery);
        pkgi_draw_text(
                VITA_WIDTH - PKGI_MAIN_HLINE_EXTRA - rightw, 0, color, battery);
    }
    else
    {
        rightw = 0;
    }

    char text[256];
    int left = pkgi_text_width(search_text) + PKGI_MAIN_TEXT_PADDING;
    int right = rightw + PKGI_MAIN_TEXT_PADDING;

    if (search_active)
        pkgi_snprintf(
                text,
                sizeof(text),
                "%s >> %s <<",
                pkgi_mode_to_string(mode).c_str(),
                search_text);
    else
        pkgi_snprintf(
                text, sizeof(text), "%s", pkgi_mode_to_string(mode).c_str());

    pkgi_clip_set(
            left,
            0,
            VITA_WIDTH - right - left,
            font_height + PKGI_MAIN_HLINE_EXTRA);
    pkgi_draw_text(
            (VITA_WIDTH - pkgi_text_width(text)) / 2,
            0,
            PKGI_COLOR_TEXT_TAIL,
            text);
    pkgi_clip_remove();
}

uint64_t last_progress_time;
uint64_t last_progress_offset;
uint64_t last_progress_speed;

uint64_t get_speed(const uint64_t download_offset)
{
    const uint64_t now = pkgi_time_msec();
    const uint64_t progress_time = now - last_progress_time;
    if (progress_time < 1000)
        return last_progress_speed;

    const uint64_t progress_data = download_offset - last_progress_offset;
    last_progress_speed = progress_data * 1000 / progress_time;
    last_progress_offset = download_offset;
    last_progress_time = now;

    return last_progress_speed;
}

struct TextSegment
{
    std::string text;
    uint32_t color;
};

int segments_width(const std::vector<TextSegment>& segments)
{
    int width = 0;
    for (const auto& segment : segments)
        width += pkgi_text_width(segment.text.c_str());
    return width;
}

void append_text_segment(
        std::vector<TextSegment>& segments,
        const std::string& text)
{
    if (!text.empty())
        segments.push_back({ text, PKGI_COLOR_TEXT_TAIL });
}

void append_button_segment(std::vector<TextSegment>& segments, uint32_t button)
{
    const char* text = pkgi_button_str(button);
    if (text[0] != 0)
        segments.push_back({ text, pkgi_button_color(button) });
}

void draw_centered_segments(
        int y,
        int left,
        int right,
        const std::vector<TextSegment>& segments)
{
    const int width = segments_width(segments);
    const int area_width = VITA_WIDTH - left - right;
    int x = left + (area_width - width) / 2;

    for (const auto& segment : segments)
    {
        pkgi_draw_text(x, y, segment.color, segment.text.c_str());
        x += pkgi_text_width(segment.text.c_str());
    }
}

void pkgi_do_tail(Downloader& downloader)
{
    char text[256];

    pkgi_draw_rect(
            0, bottom_y, VITA_WIDTH, PKGI_MAIN_HLINE_HEIGHT, PKGI_COLOR_HLINE);

    const auto current_download = downloader.get_current_download();

    uint64_t download_offset;
    uint64_t download_size;
    std::tie(download_offset, download_size) =
            downloader.get_current_download_progress();
    // avoid divide by 0
    if (download_size == 0)
        download_size = 1;

    if (current_download)
    {
        const int progress_height = font_height + PKGI_MAIN_ROW_PADDING - 1;
        const int progress_width =
                VITA_WIDTH * download_offset / download_size;
        pkgi_draw_rect(
                0,
                bottom_y + PKGI_MAIN_HLINE_HEIGHT,
                VITA_WIDTH,
                progress_height,
                PKGI_COLOR_PROGRESS_BACKGROUND);
        pkgi_draw_rect(
                0,
                bottom_y + PKGI_MAIN_HLINE_HEIGHT,
                progress_width,
                progress_height,
                PKGI_COLOR_PROGRESS_BAR);

        const auto speed = get_speed(download_offset);
        std::string sspeed;

        if (speed > 1000 * 1024)
            sspeed = fmt::format("{:.3g} MB/s", speed / 1024.f / 1024.f);
        else if (speed > 1000)
            sspeed = fmt::format("{:.3g} KB/s", speed / 1024.f);
        else
            sspeed = fmt::format("{} B/s", speed);

        pkgi_snprintf(
                text,
                sizeof(text),
                "Downloading %s: %s (%s, %d%%)",
                type_to_string(current_download->type).c_str(),
                current_download->name.c_str(),
                sspeed.c_str(),
                static_cast<int>(download_offset * 100 / download_size));
    }
    else
        pkgi_snprintf(text, sizeof(text), "Idle");

    const uint32_t tail_status_color =
            current_download ? PKGI_COLOR_TEXT_DOWNLOAD : PKGI_COLOR_TEXT_TAIL;
    pkgi_draw_text(0, bottom_y, tail_status_color, text);
    if (mode == ModeDlcs) 
    {
        pkgi_snprintf(text, sizeof(text), "Selected items: %d/%d", selected_items.size(), 32 - pkgi_list_dir_contents("ux0:bgdl/t").size());
        pkgi_draw_text((VITA_WIDTH - pkgi_text_width(text)) / 2, bottom_y, tail_status_color, text);
    }
    const auto second_line = bottom_y + font_height + PKGI_MAIN_ROW_PADDING;

    uint32_t count = db->count();
    uint32_t total = db->total();

    if (count == total)
    {
        pkgi_snprintf(text, sizeof(text), "Count: %u", count);
    }
    else
    {
        pkgi_snprintf(text, sizeof(text), "Count: %u (%u)", count, total);
    }
    pkgi_draw_text(0, second_line, PKGI_COLOR_TEXT_TAIL, text);

    // get free space of partition only if looking at psx or psp games else show
    // ux0:
    char size[64];
    if (mode == ModePsxGames || mode == ModePspGames)
    {
        pkgi_friendly_size(
                size,
                sizeof(size),
                pkgi_get_free_space(pkgi_get_mode_partition()));
    }
    else
    {
        pkgi_friendly_size(size, sizeof(size), pkgi_get_free_space("ux0:"));
    }

    char free[64];
    pkgi_snprintf(free, sizeof(free), "Free: %s", size);

    int rightw = pkgi_text_width(free);
    pkgi_draw_text(
            VITA_WIDTH - PKGI_MAIN_HLINE_EXTRA - rightw,
            second_line,
            PKGI_COLOR_TEXT_TAIL,
            free);

    int left = pkgi_text_width(text) + PKGI_MAIN_TEXT_PADDING;
    int right = rightw + PKGI_MAIN_TEXT_PADDING;

    std::vector<TextSegment> bottom_segments;
    if (pkgi_overlay_is_open() || pkgi_dialog_is_open())
    {
        append_button_segment(bottom_segments, pkgi_ok_button());
        append_text_segment(bottom_segments, " select ");
        append_button_segment(bottom_segments, pkgi_cancel_button());
        append_text_segment(bottom_segments, " close");
    }
    else if (pkgi_menu_is_open())
    {
        append_button_segment(bottom_segments, pkgi_ok_button());
        append_text_segment(bottom_segments, " select  ");
        append_button_segment(bottom_segments, PKGI_BUTTON_T);
        append_text_segment(bottom_segments, " close  ");
        append_button_segment(bottom_segments, pkgi_cancel_button());
        append_text_segment(bottom_segments, " cancel");
    }
    else
    {
        if (mode == ModeGames || mode == ModePspGames)
        {
            append_button_segment(bottom_segments, pkgi_ok_button());
            append_text_segment(bottom_segments, " details ");
        }
        else
        {
            DbItem* item = db->get(selected_item);
            if (item && item->presence == PresenceInstalling)
            {
                append_button_segment(bottom_segments, pkgi_ok_button());
                append_text_segment(bottom_segments, " cancel ");
            }
            else if (item && item->presence != PresenceInstalled)
            {
                append_button_segment(bottom_segments, pkgi_ok_button());
                append_text_segment(bottom_segments, " install ");
            }
        }
        append_button_segment(bottom_segments, PKGI_BUTTON_T);
        append_text_segment(bottom_segments, " menu ");
        if (mode == ModeDlcs)
        {
            append_button_segment(bottom_segments, PKGI_BUTTON_S);
            append_text_segment(bottom_segments, " select ");
        }
        append_button_segment(bottom_segments, pkgi_cancel_button());
        append_text_segment(bottom_segments, " home");
    }

    pkgi_clip_set(
            left,
            second_line,
            VITA_WIDTH - right - left,
            VITA_HEIGHT - second_line);
    draw_centered_segments(second_line, left, right, bottom_segments);
    pkgi_clip_remove();
}

void pkgi_do_error(void)
{
    pkgi_draw_text(
            (VITA_WIDTH - pkgi_text_width(error_state)) / 2,
            VITA_HEIGHT / 2,
            PKGI_COLOR_TEXT_ERROR,
            error_state);
}

void reposition(void)
{
    uint32_t count = db->count();
    if (first_item + selected_item < count)
    {
        return;
    }

    uint32_t max_items = (avail_height + font_height + PKGI_MAIN_ROW_PADDING -
                          1) / (font_height + PKGI_MAIN_ROW_PADDING) -
                         1;
    if (count > max_items)
    {
        uint32_t delta = selected_item - first_item;
        first_item = count - max_items;
        selected_item = first_item + delta;
    }
    else
    {
        first_item = 0;
        selected_item = 0;
    }
}

void pkgi_reload()
{
    try
    {
        configure_db(db.get(), search_active ? search_text : NULL, &config);
    }
    catch (const std::exception& e)
    {
        LOGFE("Database reload failed: {}", e.what());
        pkgi_dialog_error(
                fmt::format(
                        "failed to reload db: {}, try to refresh?", e.what())
                        .c_str());
    }
}

void pkgi_open_db()
{
    try
    {
        first_item = 0;
        selected_item = 0;
        db = std::make_unique<TitleDatabase>(pkgi_get_config_folder());

        comppack_db_games = std::make_unique<CompPackDatabase>(
                std::string(pkgi_get_config_folder()) + "/comppack.db");
        comppack_db_updates = std::make_unique<CompPackDatabase>(
                std::string(pkgi_get_config_folder()) + "/comppack_updates.db");
    }
    catch (const std::exception& e)
    {
        LOGFE("Database open failed: {}", e.what());
        throw formatEx<std::runtime_error>(
                "DB initialization error: %s\nTry to delete them?");
    }

    pkgi_reload();
}
}

// Deliberately defined OUTSIDE the anonymous namespace above: other
// translation units (gridview.cpp) call these (declared in pkgi.hpp), and
// anonymous-namespace members have internal linkage even without `static`,
// so they'd be invisible to other TUs from inside it.
const char* pkgi_get_ok_str(void)
{
    return pkgi_button_str(pkgi_ok_button());
}

const char* pkgi_get_cancel_str(void)
{
    return pkgi_button_str(pkgi_cancel_button());
}

const char* pkgi_button_str(uint32_t button)
{
    switch (button)
    {
    case PKGI_BUTTON_X:
        return PKGI_UTF8_X;
    case PKGI_BUTTON_O:
        return PKGI_UTF8_O;
    case PKGI_BUTTON_T:
        return PKGI_UTF8_T;
    case PKGI_BUTTON_S:
        return PKGI_UTF8_S;
    default:
        return "";
    }
}

uint32_t pkgi_button_color(uint32_t button)
{
    switch (button)
    {
    case PKGI_BUTTON_X:
        return PKGI_COLOR_BUTTON_CROSS;
    case PKGI_BUTTON_O:
        return PKGI_COLOR_BUTTON_CIRCLE;
    case PKGI_BUTTON_T:
        return PKGI_COLOR_BUTTON_TRIANGLE;
    case PKGI_BUTTON_S:
        return PKGI_COLOR_BUTTON_SQUARE;
    default:
        return PKGI_COLOR_TEXT_TAIL;
    }
}

// ── Alphabetical name-group jump (LT/RT) ────────────────────────────────────
// db/pkgi_time_msec/pkgi_draw_rect/etc. stay reachable here via the implicit
// using-directive the anonymous namespace injects.
static bool pkgi_utf8_next_codepoint(
        const std::string& text,
        size_t& pos,
        uint32_t& codepoint)
{
    if (pos >= text.size())
        return false;

    const unsigned char c = static_cast<unsigned char>(text[pos]);
    if (c < 0x80)
    {
        codepoint = c;
        pos += 1;
        return true;
    }
    if ((c & 0xE0) == 0xC0 && pos + 1 < text.size())
    {
        const unsigned char c1 = static_cast<unsigned char>(text[pos + 1]);
        codepoint = ((c & 0x1F) << 6) | (c1 & 0x3F);
        pos += 2;
        return true;
    }
    if ((c & 0xF0) == 0xE0 && pos + 2 < text.size())
    {
        const unsigned char c1 = static_cast<unsigned char>(text[pos + 1]);
        const unsigned char c2 = static_cast<unsigned char>(text[pos + 2]);
        codepoint = ((c & 0x0F) << 12) | ((c1 & 0x3F) << 6) |
                    (c2 & 0x3F);
        pos += 3;
        return true;
    }
    if ((c & 0xF8) == 0xF0 && pos + 3 < text.size())
    {
        const unsigned char c1 = static_cast<unsigned char>(text[pos + 1]);
        const unsigned char c2 = static_cast<unsigned char>(text[pos + 2]);
        const unsigned char c3 = static_cast<unsigned char>(text[pos + 3]);
        codepoint = ((c & 0x07) << 18) | ((c1 & 0x3F) << 12) |
                    ((c2 & 0x3F) << 6) | (c3 & 0x3F);
        pos += 4;
        return true;
    }

    // Invalid UTF-8 sequence, skip one byte.
    pos += 1;
    return false;
}

static bool pkgi_is_other_script(uint32_t c)
{
    // CJK and East Asian blocks.
    if ((0x3040 <= c && c <= 0x30FF) ||  // Hiragana/Katakana
        (0x31F0 <= c && c <= 0x31FF) ||  // Katakana Phonetic Extensions
        (0x3400 <= c && c <= 0x4DBF) ||  // CJK Extension A
        (0x4E00 <= c && c <= 0x9FFF) ||  // CJK Unified Ideographs
        (0xF900 <= c && c <= 0xFAFF) ||  // CJK Compatibility Ideographs
        (0xAC00 <= c && c <= 0xD7AF) ||  // Hangul Syllables
        (0x1100 <= c && c <= 0x11FF) ||  // Hangul Jamo
        (0x3130 <= c && c <= 0x318F) ||  // Hangul Compatibility Jamo
        (0x20000 <= c && c <= 0x2FA1F) || // Additional CJK
        (0x3000 <= c && c <= 0x303F))    // CJK Symbols and Punctuation
        return true;
    return false;
}

int pkgi_name_group(const std::string& name)
{
    size_t i = 0;
    while (i < name.size() && std::isspace(static_cast<unsigned char>(name[i])))
        ++i;

    while (i < name.size())
    {
        uint32_t cp;
        if (!pkgi_utf8_next_codepoint(name, i, cp))
            continue;

        if (cp < 0x80)
        {
            if (cp >= '0' && cp <= '9')
                return 0;
            if (cp == '@')
                return 1;
            if (cp >= 'A' && cp <= 'Z')
                return static_cast<int>(cp - 'A') + 2;
            if (cp >= 'a' && cp <= 'z')
                return static_cast<int>(cp - 'a') + 2;
            if (std::ispunct(static_cast<unsigned char>(cp)))
                return 1;
            if (std::isspace(static_cast<unsigned char>(cp)))
                continue;
            return 28;
        }

        if (pkgi_is_other_script(cp))
            return 28;

        // Non-ASCII non-CJK characters are treated as Other.
        return 28;
    }

    return 28;
}

static const char* pkgi_group_label(int group)
{
    if (group == 0)
        return "0-9";
    if (group == 1)
        return "@";
    if (group >= 2 && group <= 27)
    {
        static char text[2] = "A";
        text[0] = static_cast<char>('A' + group - 2);
        return text;
    }
    return "Other";
}

int pkgi_next_group(int current, const bool present[PKGI_GROUP_COUNT], bool forward)
{
    if (current < 0 || current >= PKGI_GROUP_COUNT)
        current = 0;

    for (int step = 1; step < PKGI_GROUP_COUNT; ++step)
    {
        int idx = forward
                ? (current + step) % PKGI_GROUP_COUNT
                : (current + PKGI_GROUP_COUNT - step) % PKGI_GROUP_COUNT;
        if (present[idx])
            return idx;
    }
    return current;
}

uint32_t pkgi_first_item_with_group(int group)
{
    const uint32_t db_count = db ? db->count() : 0;
    for (uint32_t i = 0; i < db_count; ++i)
        if (pkgi_name_group(db->get(i)->name) == group)
            return i;
    return 0;
}

static std::string pkgi_group_overlay_text;
static uint32_t pkgi_group_overlay_until = 0;

void pkgi_set_group_overlay(int group)
{
    pkgi_group_overlay_text = pkgi_group_label(group);
    pkgi_group_overlay_until = pkgi_time_msec() + 2000;
}

void pkgi_draw_group_overlay()
{
    if (!pkgi_group_overlay_text.empty() &&
            pkgi_time_msec() < pkgi_group_overlay_until)
    {
        const float scale = 4.0f;
        int w = static_cast<int>(pkgi_text_width(pkgi_group_overlay_text.c_str()) * scale);
        int h = static_cast<int>(pkgi_text_height("M") * scale);
        int text_top = (VITA_HEIGHT - h) / 2;
        int x = (VITA_WIDTH - w) / 2;
        int y = text_top;
        pkgi_draw_rect(x - 12, text_top - 12, w + 24, h + 24, PKGI_COLOR_MENU_BACKGROUND);
        const uint32_t overlay_color = (0x33u << 24) | PKGI_COLOR_TEXT_HEAD;
        pkgi_draw_text_scale(x, y, overlay_color, pkgi_group_overlay_text.c_str(), scale);
    }
}

void pkgi_create_psp_rif([[maybe_unused]] std::string contentid,
                         [[maybe_unused]] uint8_t* rif)
{
#ifndef PKGI_SIMULATOR
    SceNpDrmLicense license;
    memset(&license, 0x00, sizeof(SceNpDrmLicense));
    license.account_id = 0x0123456789ABCDEFLL;
    memset(license.ecdsa_signature, 0xFF, 0x28);
    snprintf(license.content_id, sizeof(license.content_id), "%s", contentid.c_str());
    memcpy(rif, &license, PKGI_PSP_RIF_SIZE);
#endif // PKGI_SIMULATOR
}

void pkgi_queue_livearea_install(
        int type,
        const std::string& title,
        const std::string& url,
        std::vector<uint8_t> rif)
{
    pending_livearea_installs.push_back(
            PendingLiveAreaInstall{type, title, url, std::move(rif)});
    if (pending_livearea_delay_frames < 2)
        pending_livearea_delay_frames = 2;

    if (pending_livearea_installs.size() == 1)
    {
        pkgi_dialog_message(
                fmt::format("Queueing {} in LiveArea...", title).c_str(), 0);
    }
    else
    {
        pkgi_dialog_message(
                fmt::format(
                        "Queueing {} items in LiveArea...",
                        pending_livearea_installs.size())
                        .c_str(),
                0);
    }
}

void pkgi_process_pending_livearea_installs()
{
    if (pending_livearea_installs.empty())
        return;

    if (pending_livearea_delay_frames > 0)
    {
        --pending_livearea_delay_frames;
        return;
    }

    const size_t count = pending_livearea_installs.size();
    const std::string first_title = pending_livearea_installs.front().title;

    while (!pending_livearea_installs.empty())
    {
        auto install = std::move(pending_livearea_installs.front());
        pending_livearea_installs.pop_front();

        try
        {
            pkgi_start_bgdl(
                    install.type, install.title, install.url, install.rif);
        }
        catch (const std::exception& e)
        {
            pending_livearea_installs.clear();
            pkgi_dialog_error(
                    fmt::format(
                            "Failed to queue {} in LiveArea: {}",
                            install.title,
                            e.what())
                            .c_str());
            return;
        }
    }

    pkgi_dialog_message(
            (count == 1
                            ? fmt::format(
                                      "Installation of {} queued in LiveArea",
                                      first_title)
                            : fmt::format(
                                      "{} installations queued in LiveArea",
                                      count))
                    .c_str());
}


void pkgi_download_psm_runtime_if_needed() {
    if(!pkgi_is_installed("PCSI00011") && !runtime_install_queued) {
        
        uint8_t rif[PKGI_PSM_RIF_SIZE];
        char message[256];
        pkgi_zrif_decode(PSM_RUNTIME_DRMFREE_LICENSE, rif, message, sizeof(message));
        
        pkgi_queue_livearea_install(
            BgdlTypeGame,
            "PlayStation Mobile Runtime Package",
            "http://ares.dl.playstation.net/psm-runtime/IP9100-PCSI00011_00-PSMRUNTIME000000.pkg",
            std::vector<uint8_t>(rif, rif + PKGI_PSM_RIF_SIZE));
            
        runtime_install_queued = true;
    }
}


void pkgi_start_download(
    Downloader& downloader,
    const DbItem& item,
    PspInstallMode psp_install_mode)
{
    LOGF("[{}] {} - starting to install", item.content, item.name);

#ifndef PKGI_SIMULATOR
    sceIoMkdir("ux0:bgdl", 0777);
#else
    pkgi_mkdirs("usagi-pkgj/bgdl");
#endif

    try
    {
        // download PSM Runtime if a PSM game is requested to be installed ..
#ifndef PKGI_SIMULATOR
        if(mode == ModePsmGames)
            pkgi_download_psm_runtime_if_needed();
#endif
        // Just use the maximum size to be safe
        uint8_t rif[PKGI_PSM_RIF_SIZE];
        char message[256];
        if (item.zrif.empty() ||
            pkgi_zrif_decode(item.zrif.c_str(), rif, message, sizeof(message)))
        {
            const bool is_pspemudrm_mode = MODE_IS_PSPEMU(mode);
#ifndef PKGI_SIMULATOR
            const bool has_psp_bgdl =
                    is_pspemudrm_mode && pkgi_is_module_present("NoPspEmuDrm_kern");
            const bool use_psp_bgdl =
                    is_pspemudrm_mode &&
                    (psp_install_mode == PspInstallMode::LiveAreaPbp ||
                     (psp_install_mode == PspInstallMode::Auto && has_psp_bgdl));

            if (psp_install_mode == PspInstallMode::LiveAreaPbp && !has_psp_bgdl)
                throw std::runtime_error(
                        "NoPspEmuDrm is required to queue PSP installs in LiveArea");

            if (
                mode == ModeGames || mode == ModeDlcs || mode == ModeDemos || mode == ModeThemes ||
                use_psp_bgdl ||
                (mode == ModePsmGames && pkgi_is_module_present("NoPsmDrm")))
            {
                if (is_pspemudrm_mode) {
                    pkgi_create_psp_rif(item.content, rif);
                }
#else // PKGI_SIMULATOR — no bgdl / module checks; always direct download
            [[maybe_unused]] const bool use_psp_bgdl = false;
            if (mode == ModeGames || mode == ModeDlcs || mode == ModeDemos || mode == ModeThemes)
            {
#endif
                
                pkgi_queue_livearea_install(
                        mode_to_bgdl_type(mode),
                        item.name,
                        item.url,
                        std::vector<uint8_t>(rif, rif + PKGI_PSM_RIF_SIZE));
            }
            else {
                downloader.add(DownloadItem{
                        mode_to_type(mode),
                        item.name,
                        item.content,
                        item.url,
                        item.zrif.empty()
                                ? std::vector<uint8_t>{}
                                : std::vector<uint8_t>(
                                          rif, rif + PKGI_PSM_RIF_SIZE),
                        item.has_digest ? std::vector<uint8_t>(
                                                  item.digest.begin(),
                                                  item.digest.end())
                                        : std::vector<uint8_t>{},
                        is_pspemudrm_mode &&
                            psp_install_mode != PspInstallMode::LiveAreaPbp,
                        pkgi_get_mode_partition(),
                        ""});
            }
        }
        else
        {
            pkgi_dialog_error(message);
        }
    }
    catch (const std::exception& e)
    {
        pkgi_dialog_error(
                fmt::format("Failed to install {}: {}", item.name, e.what())
                        .c_str());
    }
}

int main()
{
    pkgi_start();

    try
    {
        if (!pkgi_is_unsafe_mode())
            throw std::runtime_error(
                    "Usagi PKGj requires unsafe mode to be enabled in HENkaku "
                    "settings!");

        Downloader downloader;

        downloader.refresh = [](const std::string& content)
        {
            std::lock_guard<Mutex> lock(refresh_mutex);
            content_to_refresh = content;
            need_refresh = true;
        };
        downloader.error = [](const std::string& error)
        {
            // FIXME this runs on the wrong thread
            pkgi_dialog_error(("Download failure: " + error).c_str());
        };

        LOG("Usagi PKGj started");

        config = pkgi_load_config();
        pkgi_dialog_init();

        font_height = pkgi_text_height("M");
        avail_height = VITA_HEIGHT - 3 * (font_height + PKGI_MAIN_HLINE_EXTRA);
        bottom_y = VITA_HEIGHT - 2 * font_height - PKGI_MAIN_ROW_PADDING;

        pkgi_open_db();

        browse_view = std::make_unique<BrowseView>(
        config,
                [](const BrowseNode& node)
                {
                    if (node.mode.has_value())
                    {
                        // Future: use node.group_filter to pre-filter the game
                        // list by initial letter group (e.g. "A-D").
                        pkgi_set_mode(*node.mode);
                        state = StateMain;
                        return;
                    }

                    if (!node.custom_tsv_url.empty())
                    {
                        pkgi_custom_open_list_template(
                                node.label, node.custom_tsv_url);
                    }
                });

#ifdef PKGI_SIMULATOR
        pkgi_texture background = nullptr; // no embedded assets in simulator
#else
        pkgi_texture background = pkgi_load_png(background);
#endif

        if (!config.no_version_check)
            start_update_thread();

        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad;
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;

        // Build and load the texture atlas into a texture
        int width, height;
#ifndef PKGI_SIMULATOR
        // Titles can use any character, so list whole Unicode blocks: ImGui
        // skips the code points a font has no glyph for, which bounds the atlas
        // by the contents of the font. GetGlyphRangesJapanese() only has ~3000
        // common kanji and no symbols like U+2606 (star) or U+266A (note).
        static const ImWchar latin_ranges[] = {
                0x0020, 0x00FF, // Basic Latin, Latin-1 Supplement
                0x0100, 0x017F, // Latin Extended-A
                0x2010, 0x201F, // Dashes, quotation marks
                0x2122, 0x2122, // Trade mark sign
                0x2573, 0x2573, // cross
                0x25A1, 0x25A1, // square
                0x25B3, 0x25B3, // triangle
                0x25CB, 0x25CB, // circle
                0,
        };
        // Merged after the Latin font, which wins for the glyphs it provides.
        static const ImWchar japanese_ranges[] = {
                0x0020, 0x00FF, // Basic Latin, Latin-1 Supplement
                0x0100, 0x017F, // Latin Extended-A
                0x0370, 0x04FF, // Greek, Cyrillic
                0x2010, 0x27BF, // Punctuation, symbols, arrows, dingbats
                0x3000, 0x30FF, // CJK punctuation, Hiragana, Katakana
                0x31F0, 0x31FF, // Katakana Phonetic Extensions
                0x4E00, 0x9FFF, // CJK Unified Ideographs
                0xF900, 0xFAFF, // CJK Compatibility Ideographs
                0xFF00, 0xFFEF, // Halfwidth and Fullwidth Forms
                0xFFFD, 0xFFFD, // Replacement character
                0,
        };
        if (!io.Fonts->AddFontFromFileTTF(
                    "sa0:/data/font/pvf/ltn0.pvf",
                    20.0f,
                    0,
                    latin_ranges))
            throw std::runtime_error("failed to load ltn0.pvf");
        {
            ImFontConfig merge_cfg;
            merge_cfg.MergeMode = true;
            // The default of 3 would triple the atlas size, and could exceed
            // the 4096x4096 texture limit with this many glyphs.
            merge_cfg.OversampleH = 1;
            io.Fonts->AddFontFromFileTTF(
                    "sa0:/data/font/pvf/jpn0.pvf",
                    20.0f,
                    &merge_cfg,
                    japanese_ranges);
        }

        // Glyphs only need an alpha channel: a single-channel texture takes a
        // quarter of the memory of an RGBA one. R111 samples it as white.
        io.Fonts->Flags |= ImFontAtlasFlags_NoPowerOfTwoHeight;
        uint8_t* pixels = NULL;
        io.Fonts->GetTexDataAsAlpha8(&pixels, &width, &height);
        vita2d_texture* font_texture = vita2d_create_empty_texture_format(
                width, height, SCE_GXM_TEXTURE_FORMAT_U8_R111);
        if (!font_texture)
            throw std::runtime_error("failed to create font texture");
        const auto stride = vita2d_texture_get_stride(font_texture);
        auto texture_data = (uint8_t*)vita2d_texture_get_datap(font_texture);

        for (auto y = 0; y < height; ++y)
            memcpy(texture_data + y * stride, pixels + y * width, width);

        io.Fonts->ClearTexData();
        io.Fonts->TexID = font_texture;
#else // PKGI_SIMULATOR
        uint32_t* pixels = NULL;
        io.Fonts->GetTexDataAsRGBA32((uint8_t**)&pixels, &width, &height);
        io.Fonts->TexID = reinterpret_cast<ImTextureID>(
                sim_create_font_texture(pixels, width, height));
#endif // PKGI_SIMULATOR

        init_imgui();

        pkgi_input input;
        bool grid_active_last_frame = false;
        while (pkgi_update(&input))
        {
            ImGuiIO& io = ImGui::GetIO();
            io.DeltaTime = 1.0f / 60.0f;
            io.DisplaySize.x = VITA_WIDTH;
            io.DisplaySize.y = VITA_HEIGHT;

            // Snapshot for overlays that need raw input before it is consumed.
            const pkgi_input input_snapshot = input;

            const bool has_imgui_overlay =
                    gameview || config_editor || pkgi_dialog_is_open();

            if (has_imgui_overlay || log_viewer)
            {
                // Feed D-pad to ImGui only for ImGui-managed overlays
                if (has_imgui_overlay)
                {
                    io.AddKeyEvent(
                            ImGuiKey_GamepadDpadUp,
                            input.pressed & PKGI_BUTTON_UP);
                    io.AddKeyEvent(
                            ImGuiKey_GamepadDpadDown,
                            input.pressed & PKGI_BUTTON_DOWN);
                    io.AddKeyEvent(
                            ImGuiKey_GamepadDpadLeft,
                            input.pressed & PKGI_BUTTON_LEFT);
                    io.AddKeyEvent(
                            ImGuiKey_GamepadDpadRight,
                            input.pressed & PKGI_BUTTON_RIGHT);
                    io.AddKeyEvent(
                            ImGuiKey_GamepadFaceDown,
                            input.pressed & pkgi_ok_button());
                }

                // Universal cancel / save handlers (read pressed before zeroing)
                if (gameview && !pkgi_dialog_is_open() &&
                        !(input.pressed & pkgi_cancel_button()))
                {
                    gameview->update(input_snapshot);
                }

                if (input.pressed & pkgi_cancel_button())
                {
                    if (gameview)
                    {
                        if (!gameview->handle_cancel())
                            gameview->close();
                    }
                    else if (config_editor)
                        config_editor->close();
                    else if (log_viewer)
                        log_viewer->close();
                }
                if ((input.pressed & PKGI_BUTTON_T) && config_editor)
                    config_editor->save_and_close();

                input.active  = 0;
                input.pressed = 0;
                // input.down is NOT zeroed: sdl_backend needs it to track
                // how long a key has been held (hold-repeat detection).
                // Overlays consume input via input_snapshot (taken above);
                // pkgi_do_main is inhibited by active == 0.
            }

            if (need_refresh)
            {
                std::lock_guard<Mutex> lock(refresh_mutex);
                pkgi_refresh_installed_packages();
                if (!content_to_refresh.empty())
                {
                    const auto item =
                            db->get_by_content(content_to_refresh.c_str());
                    if (item)
                        item->presence = PresenceUnknown;
                    else
                        LOGF("Post-download refresh: content ID {} not found in database",
                             content_to_refresh);
                    content_to_refresh.clear();
                }
                if (gameview)
                    gameview->refresh();
                need_refresh = false;
            }

            ImGui::NewFrame();

            pkgi_draw_texture(background, 0, 0);

            // Grid view caches a per-visible-cell download/decode state
            // (not the displayed textures — see GridTexturePool); drop it
            // as soon as the grid stops being the active renderer (mode
            // switch, toggling grid off, leaving StateMain via cancel)
            // instead of waiting for a sync() call that may never come for
            // an inactive screen.
            {
                const bool grid_active_now = state == StateMain &&
                        config.grid_view && pkgi_grid_supported_mode(mode);
                if (!grid_active_now && grid_active_last_frame)
                    pkgi_grid_deactivate();
                grid_active_last_frame = grid_active_now;
            }

            // Browse view renders its own header/footer; skip pkgi_do_head()
            // in that state to avoid a conflicting title bar.
            if (state != StateBrowse)
                pkgi_do_head();
            switch (state)
            {
            case StateError:
                pkgi_do_error();
                break;

            case StateRefreshing:
                pkgi_do_refresh();
                break;

            case StateBrowse:
                // At the root of the browse tree, Back does nothing.
                browse_view->update(input);
                browse_view->render();
                // Consume all input so menu / overlays do not react this frame.
                input.active  = 0;
                input.pressed = 0;
                break;

            case StateMain:
            {
                pkgi_input* main_input =
                        pkgi_dialog_is_open() || pkgi_menu_is_open() ? NULL
                                                                      : &input;
                if (config.grid_view && pkgi_grid_supported_mode(mode))
                {
                    GridResult gr = pkgi_do_main_grid(
                            *db,
                            config,
                            main_input,
                            first_item,
                            selected_item,
                            font_height,
                            avail_height,
                            mode);
                    if (gr.item_activated)
                        pkgi_open_gameview_for_selected(downloader);
                    if (gr.open_menu_requested)
                        pkgi_open_options_menu();
                }
                else
                {
                    pkgi_do_main(downloader, main_input);
                }
                // Allow returning to the category tree with the cancel button
                // when no overlay is active.
                if (!pkgi_overlay_is_open() && !pkgi_dialog_is_open() &&
                        !pkgi_menu_is_open() &&
                        (input.pressed & pkgi_cancel_button()))
                {
                    state = StateBrowse;
                    input.pressed &= ~pkgi_cancel_button();
                }
                break;
            }
            }

            // Browse view draws its own footer; skip the game-list tail.
            if (state != StateBrowse)
                pkgi_do_tail(downloader);

            if (gameview)
            {
                // Check is_closed() BEFORE render() so that when the view
                // closes we do not add the texture to the ImGui draw list for
                // this frame. The destructor calls vita2d_wait_rendering_done()
                // which then safely covers the previous frame before freeing.
                if (gameview->is_closed())
                    gameview = nullptr;
                else
                    gameview->render();
            }

            if (config_editor)
            {
                if (config_editor->is_closed())
                {
                    const bool saved = config_editor->was_saved();
                    config_editor = nullptr;
                    if (saved)
                    {
                        config = pkgi_load_config();
                        config_temp = config;
                        pkgi_reload();
                        pkgi_mark_all_items_unknown();
                        reposition();
                    }
                }
                else
                {
                    config_editor->render();
                }
            }

            if (log_viewer)
            {
                if (log_viewer->is_closed())
                    log_viewer = nullptr;
                else
                    log_viewer->render(input_snapshot);
            }

            if (pkgi_dialog_is_open())
            {
                pkgi_do_dialog();
            }

            if (!pkgi_overlay_is_open() && !pkgi_dialog_is_open() &&
                    pkgi_dialog_input_update())
            {
                search_active = 1;
                pkgi_dialog_input_get_text(search_text, sizeof(search_text));
                configure_db(db.get(), search_text, &config);
                reposition();
            }

            // Submit this frame's ImGui draw data (grid cover images,
            // gameview, dialogs, ...) BEFORE the menu draws. The menu is
            // still raw vita2d (pkgi_draw_rect/pkgi_draw_text, immediate),
            // while ImGui batches everything and only actually reaches the
            // GPU command stream here — submitting after the menu would
            // always paint ImGui content on top of it regardless of call
            // order elsewhere in the frame, hiding the menu behind e.g. the
            // grid's cover images.
            ImGui::EndFrame();
            ImGui::Render();
            pkgi_imgui_render(ImGui::GetDrawData());

            if (pkgi_menu_is_open())
            {
                if (pkgi_do_menu(&input))
                {
                    Config new_config;
                    pkgi_menu_get(&new_config);
                    if (config_temp.sort != new_config.sort ||
                        config_temp.order != new_config.order ||
                        config_temp.filter != new_config.filter)
                    {
                        config_temp = new_config;
                        configure_db(
                                db.get(),
                                search_active ? search_text : NULL,
                                &config_temp);
                        reposition();
                    }
                }
                else
                {
                    MenuResult mres = pkgi_menu_result();
                    if (mres != MenuResultCancel)
                        selected_items.clear();
                    switch (mres)
                    {
                    case MenuResultSearch:
                        pkgi_dialog_input_text("Search", search_text);
                        break;
                    case MenuResultSearchClear:
                        search_active = 0;
                        search_text[0] = 0;
                        configure_db(db.get(), NULL, &config);
                        break;
                    case MenuResultCancel:
                        if (config_temp.sort != config.sort ||
                            config_temp.order != config.order ||
                            config_temp.filter != config.filter)
                        {
                            configure_db(
                                    db.get(),
                                    search_active ? search_text : NULL,
                                    &config);
                            reposition();
                        }
                        break;
                    case MenuResultAccept:
                        pkgi_menu_get(&config);
                        pkgi_save_config(config);
                        break;
                    case MenuResultRefresh:
                        pkgi_refresh_list();
                        break;
                    case MenuResultBackToBrowse:
                        state = StateBrowse;
                        break;
                    case MenuResultShowGames:
                        pkgi_set_mode(ModeGames);
                        break;
                    case MenuResultShowDlcs:
                        pkgi_set_mode(ModeDlcs);
                        break;
                    case MenuResultShowDemos:
                        pkgi_set_mode(ModeDemos);
                        break;
                    case MenuResultShowThemes:
                        pkgi_set_mode(ModeThemes);
                        break;
                    case MenuResultShowPsmGames:
                        pkgi_set_mode(ModePsmGames);
                        break;
                    case MenuResultShowPsxGames:
                        pkgi_set_mode(ModePsxGames);
                        break;
                    case MenuResultShowPspGames:
                        pkgi_set_mode(ModePspGames);
                        break;
                    case MenuResultShowPspDlcs:
                        pkgi_set_mode(ModePspDlcs);
                        break;
                    case MenuResultOpenConfigEditor:
                        config_editor = std::make_unique<ConfigEditor>(config);
                        break;
                    case MenuResultOpenLogViewer:
                        log_viewer = std::make_unique<LogViewer>();
                        break;
                    }
                }
            }

            pkgi_swap();
            pkgi_process_pending_livearea_installs();
        }
    }
    catch (const std::exception& e)
    {
        LOGFE("Fatal error in main loop: {}", e.what());
        state = StateError;
        pkgi_snprintf(
                error_state, sizeof(error_state), "Fatal error: %s", e.what());

        pkgi_input input;
        while (pkgi_update(&input))
        {
            pkgi_draw_rect(0, 0, VITA_WIDTH, VITA_HEIGHT, 0);
            pkgi_do_error();
            pkgi_swap();
        }
        pkgi_end();
    }

    LOG("Usagi PKGj shutting down");
    pkgi_end();
}
