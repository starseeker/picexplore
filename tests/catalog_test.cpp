#include "gui/image_store.h"
#include "gui/layout_engine.h"
#include <cassert>
#include <cmath>
#include <stdexcept>

struct CatalogTestAccess {
    static void check_visible_budget() {
        ImageStore store;
        store.MAX_DECODED_MEMORY = 64;
        store.MAX_SCALED_MEMORY = 64;
        std::vector<size_t> visible;
        for (int i = 0; i < 8; ++i) visible.push_back(store.add_image(std::to_string(i), 1));
        store.mark_visible(visible);
        for (auto id : visible) {
            store.set_thumbnail_rgb(id, store.get(id).filepath, ThumbQuality::SQUARE_64,
                std::vector<uint8_t>(48, 42), 4, 4, 1);
            assert(store.decoded_rgb_memory_used_ <= store.MAX_DECODED_MEMORY);
            assert(store.scaled_rgb_memory_used_ <= store.MAX_SCALED_MEMORY);
        }
        assert(!store.get(visible.back()).square_thumb.rgb_data.empty());
    }
};

int main() {
    CatalogTestAccess::check_visible_budget();
    ImageStore store;
    const auto a = store.add_image("a.jpg", 1, 10, 10);
    const auto b = store.add_image("b.jpg", 2, 20, 10);
    const auto c = store.add_image("c.jpg", 3, 30, 10);
    store.sort_entries(ImageStore::SortCriteria::ALPHABETICAL, false);
    assert(store.at_position(0).index == c);
    assert(store.get(a).filepath == "a.jpg");
    assert(store.get_filtered_aspects("").front().first == c);

    store.remove_image("a.jpg");
    assert(!store.contains(a));
    assert(store.get(b).filepath == "b.jpg");
    assert(store.get(c).filepath == "c.jpg");
    store.set_thumbnail_rgb(b, "b.jpg", ThumbQuality::SMALL,
                            std::vector<uint8_t>(6, 42), 2, 1, 1);
    assert(store.get(b).scaled.rgb_data.front() == 42);
    assert(store.get(c).scaled.rgb_data.empty());

    const auto replacement = store.add_image("a.jpg", 1, 10, 10);
    assert(replacement != a);
    store.set_thumbnail_rgb(a, "a.jpg", ThumbQuality::SMALL,
                            std::vector<uint8_t>(3, 99), 1, 1, 1);
    assert(store.get(replacement).scaled.rgb_data.empty());

    store.rename_image("b.jpg", "c.jpg");
    assert(!store.contains(c));
    assert(store.find_by_filepath("c.jpg") == b);
    assert(store.count() == 2);
    assert(store.get(b).index == b);
    bool rejected = false;
    try { store.get(a); } catch (const std::out_of_range&) { rejected = true; }
    assert(rejected);

    auto snapshot = store.snapshot();
    snapshot.get(b).similarity_score = 0.9;
    snapshot.get(replacement).similarity_score = 0.3;
    store.remove_image("a.jpg");
    const auto fresh = store.add_image("a.jpg", 1);
    assert(snapshot.contains(replacement));
    assert(!snapshot.contains(fresh));
    assert(store.apply_similarity(snapshot, b));
    assert(store.order().front() == b);
    assert(store.get(fresh).similarity_score == 0);
    ++store.get(b).revision;
    assert(!store.apply_similarity(snapshot, b));
    assert(snapshot.get(b).revision != store.get(b).revision);
    assert(snapshot.get(b).scaled.rgb_data.empty());

    // Public mutation APIs accept strings borrowed from the entry they mutate.
    const auto borrowed_path = store.get(b).filepath;
    store.remove_image(store.get(b).filepath);
    assert(store.find_by_filepath(borrowed_path) == static_cast<size_t>(-1));
    assert(!store.contains(b));
    assert(store.add_image(borrowed_path, 1) != b);

    store.clear();
    assert(store.add_image("b.jpg", 1) != b);

    // O(1) hash reverse index stays consistent across add, set_content_hash, rename, remove, and snapshot.
    {
        ImageStore hstore;
        const auto h1 = hstore.add_image("/d/1.jpg", 1.0, 10, 10, 100, 1, "hA");
        const auto h2 = hstore.add_image("/d/2.jpg", 1.0, 10, 10, 100, 1);
        const auto h3 = hstore.add_image("/d/3.jpg", 1.0, 10, 10, 100, 1, "hB");
        hstore.set_content_hash(h2, "hA");
        auto dups = hstore.get_filepaths_for_hash("hA", "/d/1.jpg");
        assert(dups.size() == 1 && dups[0] == "/d/2.jpg");
        hstore.rename_image("/d/2.jpg", "/d/2_renamed.jpg");
        dups = hstore.get_filepaths_for_hash("hA", "/d/1.jpg");
        assert(dups.size() == 1 && dups[0] == "/d/2_renamed.jpg");
        auto snap = hstore.snapshot();
        assert(snap.get_filepaths_for_hash("hA", "/d/1.jpg").size() == 1);
        hstore.remove_image("/d/2_renamed.jpg");
        assert(hstore.get_filepaths_for_hash("hA", "/d/1.jpg").empty());
        (void)h1; (void)h3;
    }

    // ImageFilter (substring tokens, format category, duplicates_only, errors_only) & ASPECT_RATIO sort.
    {
        ImageStore fstore;
        const auto p1 = fstore.add_image("/photos/2025/Sunset_Beach.JPG", 1.5, 300, 200, 1000, 1, "dup1");
        const auto p2 = fstore.add_image("/photos/2025/Sunset_Copy.jpg",  0.5, 100, 200, 1000, 2, "dup1");
        const auto p3 = fstore.add_image("/scans/atlas.djvu/p0001.djvu",  2.0, 400, 200, 2000, 3, "uniq2");
        const auto p4 = fstore.add_image("/scans/report.pdf/p0001_obj0005.png", 1.0, 200, 200, 500, 4, "uniq3");
        fstore.get(p4).best_quality = ThumbQuality::FAILED;
        fstore.ensure_duplicate_counts();

        // Multi-token case-insensitive query
        ImageFilter f;
        f.query = "sunset 2025";
        assert(fstore.get_filtered_aspects("", false, &f).size() == 2);
        f.query = "sunset beach";
        auto res = fstore.get_filtered_aspects("", false, &f);
        assert(res.size() == 1 && res[0].first == p1);

        // Format category filters
        f = ImageFilter{}; f.format_category = "JPG";
        assert(fstore.get_filtered_aspects("", false, &f).size() == 2);
        f.format_category = "DJVU";
        res = fstore.get_filtered_aspects("", false, &f);
        assert(res.size() == 1 && res[0].first == p3);
        f.format_category = "PDF";
        res = fstore.get_filtered_aspects("", false, &f);
        assert(res.size() == 1 && res[0].first == p4);

        // Duplicates & errors filters
        f = ImageFilter{}; f.duplicates_only = true;
        assert(fstore.get_filtered_aspects("", false, &f).size() == 2);
        f = ImageFilter{}; f.errors_only = true;
        res = fstore.get_filtered_aspects("", false, &f);
        assert(res.size() == 1 && res[0].first == p4);

        // Aspect ratio sort (portrait first vs landscape first)
        fstore.sort_entries(ImageStore::SortCriteria::ASPECT_RATIO, true);
        assert(fstore.order().front() == p2 && fstore.order().back() == p3);
        fstore.sort_entries(ImageStore::SortCriteria::ASPECT_RATIO, false);
        assert(fstore.order().front() == p3 && fstore.order().back() == p2);

        // EXIF capture timestamp parsing, EXIF_DATE sort (with mtime fallback), and snapshot_subset
        const int64_t t2020 = parse_exif_datetime_to_epoch("2020:06:15 12:30:00");
        const int64_t t2024 = parse_exif_datetime_to_epoch("2024:01:02 08:00:00");
        assert(t2020 > 1590000000LL && t2024 > t2020);
        assert(parse_exif_datetime_to_epoch("invalid") == 0);

        ImageStore estore;
        const auto e_new_exif = estore.add_image("/cam/a.jpg", 1.5, 300, 200, 100, 1000, "ha", {}, t2024);
        const auto e_old_exif = estore.add_image("/cam/b.jpg", 1.5, 300, 200, 100, 9999999999ULL, "hb", {}, t2020);
        const auto e_no_exif  = estore.add_image("/cam/c.png", 1.0, 200, 200, 100, static_cast<uintmax_t>(t2020 + 100), "hc", {}, 0);
        estore.sort_entries(ImageStore::SortCriteria::EXIF_DATE, true);
        assert(estore.order()[0] == e_old_exif && estore.order()[1] == e_no_exif && estore.order()[2] == e_new_exif);
        estore.sort_entries(ImageStore::SortCriteria::EXIF_DATE, false);
        assert(estore.order()[0] == e_new_exif && estore.order()[2] == e_old_exif);

        auto sub = estore.snapshot_subset({e_new_exif, e_old_exif});
        assert(sub.size() == 2);
        assert(sub.contains(e_new_exif) && sub.contains(e_old_exif) && !sub.contains(e_no_exif));
        assert(sub.get(e_new_exif).exif_timestamp == t2024);
    }

    LayoutEngine engine;
    auto jres = engine.compute_justified({{0, 1.5}}, 800.0, 150.0);
    assert(jres.boxes.size() == 1);
    assert(std::abs(jres.boxes[0].y - 5.0) < 1e-4);
    assert(std::abs(jres.total_height - (jres.boxes[0].y + jres.boxes[0].h + 5.0)) < 1e-4);
}
