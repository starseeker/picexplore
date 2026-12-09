#include <iostream>
#include <fstream>
#include <cassert>
#include <filesystem>
#include <tiffio.h>
#include "database.h"
#include "test_temp_dir.h"
#include "sift_feature.h"
#include "utils.h"
#include "gui/update_events.h"

namespace fs = std::filesystem;

static FileStamp make_dummy_stamp(uint64_t ino) {
    FileStamp st{};
    st.device = 1;
    st.inode = ino;
    st.size = 100;
    st.modified_ns = 1700000000000000000LL;
    st.changed_ns = 1700000000000000000LL;
    st.valid = true;
    return st;
}

int main() {
    const std::string tmp_root = make_test_temp_dir("px-db-test");
    std::string test_db = tmp_root + "/test_picexplore_dup.db";
    if (fs::exists(test_db)) fs::remove(test_db);
    if (fs::exists(test_db + "-lock")) fs::remove(test_db + "-lock");

    DatabaseManager db;
    bool ok = db.open(test_db);
    assert(ok && "Failed to open test database");

    std::string test_hash = "abcdef0123456789abcdef0123456789";
    std::string p1 = "/photos/summer/photo1.jpg";
    std::string p2 = "/photos/backup/photo1.jpg";
    std::string p3 = "/photos/archive/photo1.jpg";

    // 1. Initial state: no paths
    auto paths = db.get_paths_for_hash(test_hash);
    assert(paths.empty());

    // 2. Add paths and deduplicate
    assert(db.add_path_for_hash(test_hash, p1));
    assert(db.get_paths_for_hash(test_hash) == (std::vector<std::string>{p1}));

    assert(db.add_path_for_hash(test_hash, p2));
    assert(db.get_paths_for_hash(test_hash) == (std::vector<std::string>{p1, p2}));

    assert(db.add_path_for_hash(test_hash, p3));
    assert(db.get_paths_for_hash(test_hash).size() == 3);

    // Duplicate add is idempotent
    assert(db.add_path_for_hash(test_hash, p2));
    assert(db.get_paths_for_hash(test_hash).size() == 3);

    // Remove middle path
    assert(db.remove_path_for_hash(test_hash, p2));
    assert(db.get_paths_for_hash(test_hash) == (std::vector<std::string>{p1, p3}));

    // 3. Versioned ImageMetadata serialization and retrieval
    ImageMetadata test_meta{1234567, 1700000000, 1920, 1080};
    {
        DatabaseManager::WriteTransaction tx(db);
        assert(tx);
        assert(tx.store_image_metadata(test_hash, test_meta));
        assert(tx.commit());
    }
    ImageMetadata fetched_meta{};
    assert(db.get_image_metadata(test_hash, fetched_meta));
    assert(fetched_meta.file_size == 1234567);
    assert(fetched_meta.file_timestamp == 1700000000);
    assert(fetched_meta.orig_width == 1920);
    assert(fetched_meta.orig_height == 1080);

    // 4. Resolution-tagged SIFT features (256 vs 512 stored independently)
    {
        SiftFeatureData f256, f512;
        f256.valid = true;
        f256.global_vector.fill(0.25f);
        f512.valid = true;
        f512.global_vector.fill(0.50f);
        assert(db.store_sift_features(test_hash, 256, f256));
        assert(db.store_sift_features(test_hash, 512, f512));

        SiftFeatureData r256, r512;
        assert(db.get_sift_features(test_hash, 256, r256));
        assert(db.get_sift_features(test_hash, 512, r512));
        assert(r256.global_vector[0] == 0.25f);
        assert(r512.global_vector[0] == 0.50f);
    }

    db.close();
    fs::remove(test_db);
    if (fs::exists(test_db + "-lock")) fs::remove(test_db + "-lock");

    // 5. Legacy v1/v2 database schema rebuild on open
    {
        std::string legacy_db = tmp_root + "/test_legacy_rebuild.db";
        if (fs::exists(legacy_db)) fs::remove(legacy_db);
        if (fs::exists(legacy_db + "-lock")) fs::remove(legacy_db + "-lock");

        MDB_env* raw_env = nullptr;
        assert(mdb_env_create(&raw_env) == 0);
        assert(mdb_env_set_mapsize(raw_env, 10 * 1024 * 1024) == 0);
        assert(mdb_env_open(raw_env, legacy_db.c_str(), MDB_NOSUBDIR, 0664) == 0);
        MDB_txn* raw_txn = nullptr;
        assert(mdb_txn_begin(raw_env, nullptr, 0, &raw_txn) == 0);
        MDB_dbi raw_dbi = 0;
        assert(mdb_dbi_open(raw_txn, nullptr, 0, &raw_dbi) == 0);
        MDB_val k{14, const_cast<char*>("file:/old.jpg")}, v{8, const_cast<char*>("old_hash")};
        assert(mdb_put(raw_txn, raw_dbi, &k, &v, 0) == 0);
        assert(mdb_txn_commit(raw_txn) == 0);
        mdb_env_close(raw_env);

        DatabaseManager upgraded;
        assert(upgraded.open(legacy_db));
        assert(upgraded.get_all_images().empty()); // legacy v1/v2 data cleanly cleared
        std::string h;
        assert(!upgraded.get_hash_for_path("/old.jpg", h));
        upgraded.close();
        fs::remove(legacy_db);
        if (fs::exists(legacy_db + "-lock")) fs::remove(legacy_db + "-lock");
    }

    // 6. Parallel directory scanning with duplicate files and metadata caching
    std::string test_dir = tmp_root + "/test_dup_scan_dir";
    fs::remove_all(test_dir);
    fs::create_directories(test_dir + "/sub1");
    fs::create_directories(test_dir + "/sub2");

    std::vector<uint8_t> rgb_64(64 * 64 * 3, 128);
    std::vector<uint8_t> jpg_data = encode_jpeg(rgb_64.data(), 64, 64, 90);
    assert(!jpg_data.empty());
    {
        std::ofstream f1(test_dir + "/sub1/a.jpg", std::ios::binary);
        f1.write(reinterpret_cast<const char*>(jpg_data.data()), jpg_data.size());
        std::ofstream f2(test_dir + "/sub2/a_copy.jpg", std::ios::binary);
        f2.write(reinterpret_cast<const char*>(jpg_data.data()), jpg_data.size());
        std::ofstream f3(test_dir + "/a_dup.jpg", std::ios::binary);
        f3.write(reinterpret_cast<const char*>(jpg_data.data()), jpg_data.size());
    }

    std::string scan_db_path = tmp_root + "/test_dup_scan.db";
    if (fs::exists(scan_db_path)) fs::remove(scan_db_path);
    if (fs::exists(scan_db_path + "-lock")) fs::remove(scan_db_path + "-lock");

    DatabaseManager scan_db;
    assert(scan_db.open(scan_db_path));
    Timer timer;
    StatusReporter reporter(10);
    int scanned = scan_db.scan_directory_parallel(test_dir, timer, reporter, 2);
    assert(scanned == 3);

    auto all_imgs = scan_db.get_all_images();
    assert(all_imgs.size() == 3);
    assert(!all_imgs[0].hash.empty());
    assert(all_imgs[0].hash == all_imgs[1].hash);
    assert(all_imgs[1].hash == all_imgs[2].hash);
    assert(all_imgs[0].file_size == jpg_data.size());
    assert(all_imgs[0].file_timestamp > 0);
    assert(all_imgs[0].orig_width == 64);
    assert(all_imgs[0].orig_height == 64);

    // Concurrent lock-free read on SAME DatabaseManager while WriteTransaction is active!
    {
        DatabaseManager::WriteTransaction active_tx(scan_db);
        assert(active_tx);
        auto sub1_imgs = scan_db.get_images_for_directory(test_dir + "/sub1/");
        assert(sub1_imgs.size() == 1);
        assert(sub1_imgs[0].path == test_dir + "/sub1/a.jpg");
        assert(scan_db.get_images_for_directory("/nonexistent/dir").empty());
    }

    std::vector<uint8_t> sq128_check, sq64_check;
    assert(scan_db.get_thumbnail(all_imgs[0].hash, "sq128", sq128_check) && !sq128_check.empty());
    assert(scan_db.get_thumbnail(all_imgs[0].hash, "sq64", sq64_check) && !sq64_check.empty());
    // Native 64x64 image should not store redundant 128..2048 duplicates
    std::vector<uint8_t> redundant_2048;
    assert(!scan_db.get_thumbnail(all_imgs[0].hash, "2048", redundant_2048));

    auto dup_paths = scan_db.get_paths_for_hash(all_imgs[0].hash);
    assert(dup_paths.size() == 3);
    scan_db.close();
    fs::remove(scan_db_path);
    if (fs::exists(scan_db_path + "-lock")) fs::remove(scan_db_path + "-lock");
    fs::remove_all(test_dir);

    // 7. Unified Cache Parent/Child Sharing
    std::string unified_dir = tmp_root + "/test_unified_dir";
    fs::remove_all(unified_dir);
    fs::create_directories(unified_dir + "/parent/child");

    std::vector<uint8_t> rgb_parent(128 * 128 * 3, 200);
    std::vector<uint8_t> jpg_data2 = encode_jpeg(rgb_parent.data(), 128, 128, 90);
    assert(!jpg_data2.empty());
    {
        std::ofstream f1(unified_dir + "/parent/child/child_img.jpg", std::ios::binary);
        f1.write(reinterpret_cast<const char*>(jpg_data.data()), jpg_data.size());
        std::ofstream f2(unified_dir + "/parent/parent_img.jpg", std::ios::binary);
        f2.write(reinterpret_cast<const char*>(jpg_data2.data()), jpg_data2.size());
    }

    std::string unified_db_path = tmp_root + "/test_unified_cache.db";
    if (fs::exists(unified_db_path)) fs::remove(unified_db_path);
    if (fs::exists(unified_db_path + "-lock")) fs::remove(unified_db_path + "-lock");

    {
        DatabaseManager udb;
        assert(udb.open(unified_db_path));
        Timer t;
        StatusReporter r(10);
        int cnt = udb.scan_directory_parallel(unified_dir + "/parent/child", t, r, 2);
        assert(cnt == 1);
        assert(udb.get_all_images().size() == 1);
    }
    {
        DatabaseManager udb;
        assert(udb.open(unified_db_path));
        Timer t;
        StatusReporter r(10);
        int cnt = udb.scan_directory_parallel(unified_dir + "/parent", t, r, 2);
        assert(cnt == 1);
        assert(udb.get_all_images().size() == 2);
    }
    fs::remove(unified_db_path);
    if (fs::exists(unified_db_path + "-lock")) fs::remove(unified_db_path + "-lock");
    fs::remove_all(unified_dir);

    // 8. Batch Scanning of TIFF Files
    std::string tiff_dir = tmp_root + "/test_tiff_scan_dir";
    fs::remove_all(tiff_dir);
    fs::create_directories(tiff_dir);
    std::string tiff_file = tiff_dir + "/sample.tif";

    TIFF* tif = TIFFOpen(tiff_file.c_str(), "w");
    assert(tif != nullptr);
    TIFFSetField(tif, TIFFTAG_IMAGEWIDTH, 120);
    TIFFSetField(tif, TIFFTAG_IMAGELENGTH, 90);
    TIFFSetField(tif, TIFFTAG_SAMPLESPERPIXEL, 3);
    TIFFSetField(tif, TIFFTAG_BITSPERSAMPLE, 8);
    TIFFSetField(tif, TIFFTAG_ORIENTATION, ORIENTATION_TOPLEFT);
    TIFFSetField(tif, TIFFTAG_PLANARCONFIG, PLANARCONFIG_CONTIG);
    TIFFSetField(tif, TIFFTAG_PHOTOMETRIC, PHOTOMETRIC_RGB);
    std::vector<uint8_t> tiff_row(120 * 3, 180);
    for (int y = 0; y < 90; ++y) {
        assert(TIFFWriteScanline(tif, tiff_row.data(), y, 0) >= 0);
    }
    TIFFClose(tif);

    std::string tiff_db_path = tmp_root + "/test_tiff_scan.db";
    if (fs::exists(tiff_db_path)) fs::remove(tiff_db_path);
    if (fs::exists(tiff_db_path + "-lock")) fs::remove(tiff_db_path + "-lock");

    DatabaseManager tiff_db;
    assert(tiff_db.open(tiff_db_path));
    Timer tt;
    StatusReporter tr(10);
    assert(tiff_db.scan_directory_parallel(tiff_dir, tt, tr, 2) == 1);

    auto tiff_imgs = tiff_db.get_all_images();
    assert(tiff_imgs.size() == 1);
    assert(tiff_imgs[0].orig_width == 120);
    assert(tiff_imgs[0].orig_height == 90);
    assert(!tiff_imgs[0].hash.empty());

    std::vector<uint8_t> sq_data, sz_data;
    assert(tiff_db.get_thumbnail(tiff_imgs[0].hash, "sq128", sq_data) && !sq_data.empty());
    assert(tiff_db.get_thumbnail(tiff_imgs[0].hash, "64", sz_data) && !sz_data.empty());

    std::vector<uint8_t> tiff_scaled_rgb;
    int tiff_out_w = 0, tiff_out_h = 0, tiff_orig_w = 0, tiff_orig_h = 0;
    assert(load_tiff_file(tiff_file, 40, 30, tiff_scaled_rgb, tiff_out_w, tiff_out_h, &tiff_orig_w, &tiff_orig_h));
    assert(tiff_out_w == 40 && tiff_out_h == 30);
    assert(tiff_orig_w == 120 && tiff_orig_h == 90);
    tiff_db.close();
    fs::remove(tiff_db_path);
    if (fs::exists(tiff_db_path + "-lock")) fs::remove(tiff_db_path + "-lock");
    fs::remove_all(tiff_dir);

    assert(is_square_quality(ThumbQuality::SQUARE_64));
    assert(is_square_quality(ThumbQuality::SQUARE_128));
    assert(!is_square_quality(ThumbQuality::SMALL));
    assert(!is_square_quality(ThumbQuality::XLARGE));
    assert(!is_square_quality(ThumbQuality::FULL));

    // 9. Concurrent Multi-Instance Open & Non-Blocking Read While Writer Is Active
    std::string conc_db_path = tmp_root + "/test_concurrent_instance.db";
    if (fs::exists(conc_db_path)) fs::remove(conc_db_path);
    if (fs::exists(conc_db_path + "-lock")) fs::remove(conc_db_path + "-lock");

    DatabaseManager db_writer;
    assert(db_writer.open(conc_db_path));
    {
        DatabaseManager::WriteTransaction tx(db_writer);
        assert(tx);
        assert(tx.store_file_record("/photos/a.jpg", "hash_a", make_dummy_stamp(1)));
        assert(tx.commit());
    }

    {
        DatabaseManager::WriteTransaction held_tx(db_writer);
        assert(held_tx);
        assert(held_tx.store_file_record("/photos/b.jpg", "hash_b", make_dummy_stamp(2)));

        DatabaseManager db_reader;
        assert(db_reader.open(conc_db_path));
        assert(db_reader.get_env() == db_writer.get_env());

        {
            DatabaseManager alias;
            assert(alias.open((tmp_root + "/./test_concurrent_instance.db")));
            assert(alias.get_env() == db_writer.get_env());
            alias.close();
        }

        std::string found_hash;
        assert(db_reader.get_hash_for_path("/photos/a.jpg", found_hash) && found_hash == "hash_a");
        assert(db_reader.get_paths_for_hash("hash_a") == (std::vector<std::string>{"/photos/a.jpg"}));
        // Even calling read methods on db_writer itself is safe while held_tx is active!
        assert(db_writer.get_hash_for_path("/photos/a.jpg", found_hash) && found_hash == "hash_a");
        assert(!db_writer.get_hash_for_path("/photos/b.jpg", found_hash)); // uncommitted

        assert(held_tx.commit());
        assert(db_reader.get_hash_for_path("/photos/b.jpg", found_hash) && found_hash == "hash_b");
        db_reader.close();
    }
    db_writer.close();
    fs::remove(conc_db_path);
    if (fs::exists(conc_db_path + "-lock")) fs::remove(conc_db_path + "-lock");

    // 10. Directory prefix query isolation
    std::string filter_db_path = tmp_root + "/test_dir_filter.db";
    if (fs::exists(filter_db_path)) fs::remove(filter_db_path);
    if (fs::exists(filter_db_path + "-lock")) fs::remove(filter_db_path + "-lock");

    const std::string filter_root = tmp_root + "/filter_photos";
    DatabaseManager db_filter;
    assert(db_filter.open(filter_db_path));
    {
        DatabaseManager::WriteTransaction tx(db_filter);
        assert(tx);
        assert(tx.store_file_record(filter_root + "/dirA/img1.jpg", "hash_1", make_dummy_stamp(10)));
        assert(tx.store_image_metadata("hash_1", ImageMetadata{123456, 1700000000, 1920, 1080}));
        assert(tx.store_file_record(filter_root + "/dirB/img2.jpg", "hash_2", make_dummy_stamp(11)));
        assert(tx.store_image_metadata("hash_2", ImageMetadata{0, 0, 800, 600}));
        assert(tx.commit());
    }

    auto dirA_images = db_filter.get_images_for_directory(filter_root + "/dirA");
    assert(dirA_images.size() == 1);
    assert(dirA_images[0].path == filter_root + "/dirA/img1.jpg");
    assert(dirA_images[0].orig_width == 1920);
    assert(dirA_images[0].orig_height == 1080);
    assert(dirA_images[0].file_size == 123456);

    auto dirB_images = db_filter.get_images_for_directory(filter_root + "/dirB");
    assert(dirB_images.size() == 1 && dirB_images[0].path == filter_root + "/dirB/img2.jpg");

    auto all_images = db_filter.get_images_for_directory(filter_root);
    assert(all_images.size() == 2);

    db_filter.close();
    fs::remove(filter_db_path);
    if (fs::exists(filter_db_path + "-lock")) fs::remove(filter_db_path + "-lock");

    // 11. Batched Garbage Collection & concurrent revival safety
    std::string gc_db_path = tmp_root + "/test_picexplore_gc.db";
    std::string gc_test_dir = tmp_root + "/test_picexplore_gc_files";
    std::string gc_tile_dir = tmp_root + "/test_picexplore_gc_cache";
    if (fs::exists(gc_db_path)) fs::remove(gc_db_path);
    if (fs::exists(gc_db_path + "-lock")) fs::remove(gc_db_path + "-lock");
    fs::remove_all(gc_test_dir);
    fs::remove_all(gc_tile_dir);

    fs::create_directories(gc_test_dir);
    std::string real_file = gc_test_dir + "/real_image.jpg";
    std::string stale_file = gc_test_dir + "/deleted_image.jpg";
    { std::ofstream ofs(real_file); ofs << "dummy image data"; }

    fs::create_directories(gc_tile_dir + "/tiles/hash_real");
    fs::create_directories(gc_tile_dir + "/tiles/hash_stale");
    { std::ofstream ofs1(gc_tile_dir + "/tiles/hash_real/tile_0.png"); ofs1 << "tile"; }
    { std::ofstream ofs2(gc_tile_dir + "/tiles/hash_stale/tile_0.png"); ofs2 << "tile"; }

    DatabaseManager db_gc;
    assert(db_gc.open(gc_db_path));
    {
        DatabaseManager::WriteTransaction tx(db_gc);
        assert(tx);
        assert(tx.store_file_record(real_file, "hash_real", make_dummy_stamp(20)));
        assert(tx.store_thumbnail("hash_real", "128", {1, 2, 3}));
        assert(tx.store_image_metadata("hash_real", ImageMetadata{100, 1700000000, 800, 600}));

        assert(tx.store_file_record(stale_file, "hash_stale", make_dummy_stamp(21)));
        assert(tx.store_thumbnail("hash_stale", "128", {4, 5, 6}));
        assert(tx.store_thumbnail("hash_stale", "custom_any", {9, 9}));
        assert(tx.store_image_metadata("hash_stale", ImageMetadata{200, 1700000000, 1024, 768}));
        assert(tx.commit());
    }

    int gc_checked = 0, gc_total = 0, gc_pruned = 0;
    int pruned_count = db_gc.garbage_collect(gc_tile_dir, [&](int c, int t, int p) {
        gc_checked = c; gc_total = t; gc_pruned = p;
    });

    assert(pruned_count == 1 && gc_pruned == 1 && gc_checked == 2);

    std::string found_hash;
    assert(db_gc.get_hash_for_path(real_file, found_hash) && found_hash == "hash_real");
    std::vector<uint8_t> thumb;
    assert(db_gc.get_thumbnail("hash_real", "128", thumb) && thumb.size() == 3);
    assert(fs::exists(gc_tile_dir + "/tiles/hash_real/tile_0.png"));

    assert(!db_gc.get_hash_for_path(stale_file, found_hash));
    assert(!db_gc.get_thumbnail("hash_stale", "128", thumb));
    assert(!db_gc.get_thumbnail("hash_stale", "custom_any", thumb)); // cursor prefix deletes ALL tiers
    ImageMetadata dummy_meta{};
    assert(!db_gc.get_image_metadata("hash_stale", dummy_meta));
    assert(!fs::exists(gc_tile_dir + "/tiles/hash_stale"));

    // Revival race test: new path added concurrently during GC progress callback is preserved
    {
        DatabaseManager::WriteTransaction tx(db_gc);
        assert(tx);
        assert(tx.store_file_record(stale_file, "hash_revived", make_dummy_stamp(22)));
        assert(tx.store_thumbnail("hash_revived", "128", {7, 8, 9}));
        assert(tx.commit());
    }
    bool revived = false;
    const auto revived_file = gc_test_dir + "/revived.jpg";
    const int second_gc = db_gc.garbage_collect(gc_tile_dir, [&](int, int, int) {
        if (revived) return;
        revived = true;
        std::ofstream(revived_file) << "live";
        DatabaseManager peer;
        assert(peer.open(gc_db_path));
        DatabaseManager::WriteTransaction tx(peer);
        assert(tx);
        assert(tx.store_file_record(revived_file, "hash_revived", make_dummy_stamp(23)));
        assert(tx.commit());
    });
    assert(second_gc == 0);
    assert(db_gc.get_paths_for_hash("hash_revived") == std::vector<std::string>{revived_file});
    assert(db_gc.get_thumbnail("hash_revived", "128", thumb));

    db_gc.close();
    fs::remove(gc_db_path);
    if (fs::exists(gc_db_path + "-lock")) fs::remove(gc_db_path + "-lock");
    fs::remove_all(gc_test_dir);
    fs::remove_all(gc_tile_dir);

    // 12. Rollback & multi-thread write contention
    std::string tx_db_path = tmp_root + "/test_file_hash.db";
    if (fs::exists(tx_db_path)) fs::remove(tx_db_path);
    if (fs::exists(tx_db_path + "-lock")) fs::remove(tx_db_path + "-lock");

    DatabaseManager hash_db;
    assert(hash_db.open(tx_db_path));
    {
        DatabaseManager::WriteTransaction transaction(hash_db);
        assert(transaction);
        assert(transaction.add_path_for_hash("rollback_good", "/photos/ok.jpg"));
        assert(!transaction.add_path_for_hash(std::string(1024, 'x'), "/photos/too_long.jpg"));
        assert(!transaction.commit());
    }
    assert(hash_db.get_paths_for_hash("rollback_good").empty());
    {
        DatabaseManager::WriteTransaction transaction(hash_db);
        assert(transaction);
        assert(transaction.add_path_for_hash("rollback_scope", "/photos/ok2.jpg"));
        // Leaving scope without commit() aborts cleanly.
    }
    assert(hash_db.get_paths_for_hash("rollback_scope").empty());

    std::vector<std::thread> writers;
    for (int t = 0; t < 4; ++t) {
        writers.emplace_back([&, t] {
            DatabaseManager peer;
            assert(peer.open(tx_db_path));
            assert(peer.get_env() == hash_db.get_env());
            for (int i = 0; i < 20; ++i) {
                DatabaseManager::WriteTransaction transaction(peer);
                assert(transaction);
                assert(transaction.add_path_for_hash("shared", "/photos/" + std::to_string(t) + "-" + std::to_string(i)));
                assert(transaction.commit());
            }
        });
    }
    for (auto& writer : writers) writer.join();
    assert(hash_db.get_paths_for_hash("shared").size() == 80);

    hash_db.close();
    fs::remove(tx_db_path);
    if (fs::exists(tx_db_path + "-lock")) fs::remove(tx_db_path + "-lock");

    std::cout << "All v3 database, concurrent transaction, SIFT resolution, schema upgrade, and batched GC tests passed!" << std::endl;
    std::error_code rm_ec;
    fs::remove_all(tmp_root, rm_ec);
    return 0;
}
