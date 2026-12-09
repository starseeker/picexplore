#include <iostream>
#include <cassert>
#include <vector>
#include <filesystem>
#include "gui/app_settings.h"
#include "platform.h"
#include "test_temp_dir.h"

int main() {
    std::cout << "Testing AppSettings..." << std::endl;
    std::string test_cache = make_test_temp_dir("picexplore_test_settings");
    platform::set_env("PICEXPLORE_CACHE_DIR", test_cache.c_str());
    std::filesystem::remove_all(test_cache);

    AppSettings s;
    s.save_window_size = true;
    s.window_width = 1440;
    s.window_height = 900;
    s.window_x = 100;
    s.window_y = 150;
    s.hierarchy_thumbnail_threshold = 12.0;
    s.deduplicate_flat_views = false;
    s.sift_thumbnail_size = 256;
    s.default_layout = "justified";
    s.default_treemap_metric = "pixel-area";
    s.default_treemap_style = "cushion";
    s.default_row_height = 180.0;
    s.default_sort_order = "file-size-desc";
    s.info_panel_visible = true;
    s.info_panel_width = 340;
    s.info_panel_font_size = 18;
    s.show_minimap = false;
    s.tile_cache_max_mb = 2048;

    s.save();

    AppSettings loaded;
    loaded.load();

    assert(loaded.save_window_size == true);
    assert(loaded.window_width == 1440);
    assert(loaded.window_height == 900);
    assert(loaded.window_x == 100);
    assert(loaded.window_y == 150);
    assert(loaded.hierarchy_thumbnail_threshold == 12.0);
    assert(loaded.deduplicate_flat_views == false);
    assert(loaded.sift_thumbnail_size == 256);
    assert(loaded.default_layout == "justified");
    assert(loaded.default_treemap_metric == "pixel-area");
    assert(loaded.default_treemap_style == "cushion");
    assert(loaded.default_row_height == 180.0);
    assert(loaded.default_sort_order == "file-size-desc");
    assert(loaded.info_panel_visible == true);
    assert(loaded.info_panel_width == 340);
    assert(loaded.info_panel_font_size == 18);
    assert(loaded.show_minimap == false);
    assert(loaded.tile_cache_max_mb == 2048);

    // Test fresh default settings
    AppSettings fresh;
    assert(fresh.default_sort_order == "alphabetical-asc");
    assert(fresh.info_panel_visible == false);
    assert(fresh.info_panel_width == 280);
    assert(fresh.info_panel_font_size == 12);
    assert(fresh.show_minimap == true);
    assert(fresh.tile_cache_max_mb == 4096);

    // Test different sort orders
    std::vector<std::string> sort_orders = {
        "alphabetical-asc", "alphabetical-desc",
        "file-size-asc", "file-size-desc",
        "date-asc", "date-desc",
        "pixel-area-asc", "pixel-area-desc",
        "duplicate-count-asc", "duplicate-count-desc"
    };

    for (const auto& so : sort_orders) {
        AppSettings s2;
        s2.default_sort_order = so;
        s2.save();

        AppSettings loaded2;
        loaded2.load();
        assert(loaded2.default_sort_order == so);
    }

    // Verify resolve_db_path honors PICEXPLORE_CACHE_DIR and XDG_CACHE_HOME
    assert(AppSettings::resolve_db_path("", "") == (std::filesystem::path(test_cache) / "cache.db").generic_string());
    assert(AppSettings::resolve_db_path("/custom/path.db", "") == "/custom/path.db");
    platform::unset_env("PICEXPLORE_CACHE_DIR");
    platform::set_env("XDG_CACHE_HOME", (std::filesystem::path(test_cache) / "xdg").generic_string().c_str());
    assert(AppSettings::resolve_db_path("", "") == (std::filesystem::path(test_cache) / "xdg" / "picexplore" / "cache.db").generic_string());
    platform::unset_env("XDG_CACHE_HOME");

    platform::set_env("PICEXPLORE_CACHE_DIR", test_cache.c_str());
    AppSettings special;
    special.external_editor = "/opt/my \"editor\"\\bin's/edit, --flag: 1 -- \"%f\"";
    special.save();
    AppSettings special_loaded;
    special_loaded.load();
    assert(special_loaded.external_editor == special.external_editor);

    // Verify minified single-line JSON with unknown nested objects/arrays parses cleanly
    {
        std::ofstream mf(AppSettings::get_settings_path(), std::ios::binary | std::ios::trunc);
        mf << "{\"window_width\":1280,\"nested\":{\"a\":[1,2,\"x\"]},\"default_layout\":\"justified\","
              "\"show_minimap\":false,\"external_editor\":\"gimp --new \\\"%f\\\"\"}";
        mf.close();
        AppSettings min_loaded;
        min_loaded.load();
        assert(min_loaded.window_width == 1280);
        assert(min_loaded.default_layout == "justified");
        assert(min_loaded.show_minimap == false);
        assert(min_loaded.external_editor == "gimp --new \"%f\"");
    }

    std::cout << "[PASS] AppSettings save and load test passed!" << std::endl;
    std::filesystem::remove_all(test_cache);
    return 0;
}
