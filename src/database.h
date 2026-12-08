/*
 * database.h - LMDB database and thumbnail operations for picexplore
 *
 * Copyright (c) 2025-2026 Clifford Yapp
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#pragma once

#include <string>
#include <vector>
#include <memory>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <functional>
#include "lmdb.h"
#include "utils.h"
#include "pdf_image_provider.h"
#include "djvu_image_reader.h"
#include "archive_image_provider.h"
#include "concurrentqueue.h"

struct SiftFeatureData;

// Image metadata structure for cached file attributes
struct ImageMetadata {
    uint64_t file_size = 0;
    uint64_t file_timestamp = 0;
    int32_t orig_width = 0;
    int32_t orig_height = 0;
    int64_t exif_timestamp = 0; // Unix epoch seconds from EXIF DateTimeOriginal/DateTimeDigitized (0 = unknown)
};

// Image information structure
struct ImageInfo {
    std::string path;
    std::string hash;
    double aspect_ratio = 1.0;
    int best_thumb_size = 0;
    std::vector<uint8_t> thumb_data;
    int thumb_width = 0;
    int thumb_height = 0;
    uintmax_t file_size = 0;
    uintmax_t file_timestamp = 0;
    int64_t exif_timestamp = 0;
    int orig_width = 0;
    int orig_height = 0;
};

// Write task for batch database operations during parallel scanning
struct WriteTask {
    enum TaskType {
        STORE_FILE_RECORD,
        STORE_METADATA,
        STORE_THUMBNAIL,
        STORE_SIFT,
        MARK_HASH_READY
    };

    TaskType type = STORE_FILE_RECORD;
    std::string hash;
    std::string key;          // filepath for STORE_FILE_RECORD, tier for STORE_THUMBNAIL
    int resolution = 0;       // for STORE_SIFT
    FileStamp stamp;          // for STORE_FILE_RECORD
    ImageMetadata meta{};     // for STORE_METADATA
    std::vector<uint8_t> data;// JPEG bytes or serialized SIFT bytes
};

struct DatabaseEnvironment;

// Cached embedded-image directory index for a PDF container file.
struct CachedPdfContainer {
    FileStamp stamp;
    std::vector<PdfImageDescriptor> images;
};

// Cached embedded-image directory index for an Office/Archive container file.
struct CachedArchiveContainer {
    FileStamp stamp;
    std::vector<ArchiveImageDescriptor> images;
};

// Cached page index for a DjVu container file (single-page, bundled, or indirect DJVM).
struct CachedDjvuContainer {
    FileStamp stamp;
    std::vector<DjvuPageDescriptor> pages;
    std::vector<std::string> indirect_siblings;
};

// Thread-safe LMDB manager backed by named sub-databases (meta, files, hashes, thumbs, sift, containers).
// All read methods use independent lock-free scoped read transactions.
// All write mutations happen exclusively through a scoped WriteTransaction handle.
class DatabaseManager {
public:
    static constexpr int SCHEMA_VERSION = 4;

    DatabaseManager();
    ~DatabaseManager();

    DatabaseManager(const DatabaseManager&) = delete;
    DatabaseManager& operator=(const DatabaseManager&) = delete;

    class WriteTransaction {
    public:
        explicit WriteTransaction(DatabaseManager& db);
        ~WriteTransaction();

        WriteTransaction(const WriteTransaction&) = delete;
        WriteTransaction& operator=(const WriteTransaction&) = delete;

        explicit operator bool() const { return txn_ != nullptr; }
        bool commit();
        void abort();

        // File <-> Hash mapping & freshness
        bool store_file_record(const std::string& filepath, const std::string& hash, const FileStamp& stamp);
        bool remove_file_record(const std::string& filepath);
        bool add_path_for_hash(const std::string& hash, const std::string& filepath);
        bool remove_path_for_hash(const std::string& hash, const std::string& filepath);
        bool set_paths_for_hash(const std::string& hash, const std::vector<std::string>& paths);

        // Metadata, thumbnails, SIFT, readiness
        bool store_image_metadata(const std::string& hash, const ImageMetadata& meta);
        bool store_thumbnail(const std::string& hash, const std::string& tier, const std::vector<uint8_t>& jpeg);
        bool store_sift_features(const std::string& hash, int resolution, const SiftFeatureData& data);
        bool store_sift_bytes(const std::string& hash, int resolution, const std::vector<uint8_t>& bytes);
        bool mark_hash_ready(const std::string& hash);
        bool delete_hash_data(const std::string& hash);

        // PDF & Archive/Office container image index cache
        bool store_pdf_container(const std::string& pdf_path, const FileStamp& stamp,
                                 const std::vector<PdfImageDescriptor>& images);
        bool delete_pdf_container(const std::string& pdf_path);
        bool get_pdf_container(const std::string& pdf_path, CachedPdfContainer& out) const;

        bool store_archive_container(const std::string& container_path, const FileStamp& stamp,
                                     const std::vector<ArchiveImageDescriptor>& images);
        bool delete_archive_container(const std::string& container_path);
        bool get_archive_container(const std::string& container_path, CachedArchiveContainer& out) const;

        bool store_djvu_container(const std::string& djvu_path, const FileStamp& stamp,
                                  const std::vector<DjvuPageDescriptor>& pages,
                                  const std::vector<std::string>& indirect_siblings);
        bool delete_djvu_container(const std::string& djvu_path);
        bool get_djvu_container(const std::string& djvu_path, CachedDjvuContainer& out) const;

        // Transactional reads (see uncommitted writes in this transaction)
        bool get_hash_for_path(const std::string& filepath, std::string& hash_out) const;
        std::vector<std::string> get_paths_for_hash(const std::string& hash) const;
        bool get_image_metadata(const std::string& hash, ImageMetadata& meta) const;
        bool has_thumbnail(const std::string& hash, const std::string& tier) const;
        bool is_hash_ready(const std::string& hash) const;

    private:
        bool put_bytes(MDB_dbi dbi, const std::string& key, const void* data, size_t size);
        bool put_string(MDB_dbi dbi, const std::string& key, const std::string& value);
        bool del_key(MDB_dbi dbi, const std::string& key);
        bool delete_prefix(MDB_dbi dbi, const std::string& prefix);
        bool record_error(int rc);

        std::shared_ptr<DatabaseEnvironment> env_;
        std::unique_lock<std::mutex> lock_;
        MDB_txn* txn_ = nullptr;
        int error_ = 0;
    };

    bool open(const std::string& db_path);
    void close();
    bool is_open() const { return is_open_; }
    MDB_env* get_env() const;

    // Scanning and thumbnail generation
    int scan_directory_parallel(const std::string& directory, Timer& timer, StatusReporter& reporter,
                                int num_threads = 0, bool recursive = true,
                                bool include_pdfs = true, bool include_office = true, bool include_archives = true);
    int scan_files_parallel(const std::vector<std::string>& image_files, Timer& timer,
                            StatusReporter& reporter, int num_threads = 0,
                            bool include_pdfs = true, bool include_office = true, bool include_archives = true);

    // Lock-free concurrent reads (safe from any thread, even during active writes)
    std::vector<ImageInfo> get_all_images() const;
    std::vector<ImageInfo> get_images_for_directory(const std::string& directory) const;
    bool get_hash_for_path(const std::string& filepath, std::string& hash_out) const;
    bool get_valid_hash_for_path(const std::string& filepath, std::string& hash_out,
                                 FileStamp* stamp = nullptr) const;
    bool get_cached_file_record(const std::string& filepath, const FileStamp& current_stamp,
                                std::string& hash_out, ImageMetadata& meta_out,
                                int& best_thumb_size_out, bool* had_stale_record = nullptr) const;
    std::vector<std::string> get_paths_for_hash(const std::string& hash) const;
    bool get_image_metadata(const std::string& hash, ImageMetadata& meta) const;
    bool get_thumbnail(const std::string& hash, const std::string& tier, std::vector<uint8_t>& jpeg_out) const;
    bool is_hash_ready(const std::string& hash) const;
    bool load_image_info(const std::string& hash, ImageInfo& info) const;

    // Resolution-tagged SIFT cache (e.g. resolution = 256 or 512)
    bool store_sift_features(const std::string& hash, int resolution, const SiftFeatureData& data);
    bool get_sift_features(const std::string& hash, int resolution, SiftFeatureData& out_data) const;
    bool extract_sift_from_cached_thumbnail(const std::string& hash, SiftFeatureData& out_data,
                                            int preferred_size = 512);

    // Convenience single-transaction mutators
    bool add_path_for_hash(const std::string& hash, const std::string& filepath);
    bool remove_path_for_hash(const std::string& hash, const std::string& filepath);

    // PDF & Archive/Office container image index cache
    bool get_pdf_container(const std::string& pdf_path, CachedPdfContainer& out) const;
    bool store_pdf_container(const std::string& pdf_path, const FileStamp& stamp,
                             const std::vector<PdfImageDescriptor>& images);
    bool get_archive_container(const std::string& container_path, CachedArchiveContainer& out) const;
    bool store_archive_container(const std::string& container_path, const FileStamp& stamp,
                                 const std::vector<ArchiveImageDescriptor>& images);
    bool get_djvu_container(const std::string& djvu_path, CachedDjvuContainer& out) const;
    bool store_djvu_container(const std::string& djvu_path, const FileStamp& stamp,
                              const std::vector<DjvuPageDescriptor>& pages,
                              const std::vector<std::string>& indirect_siblings);

    // Batched database maintenance & cleanup
    int garbage_collect(const std::string& tile_cache_dir,
                        std::function<void(int checked, int total, int pruned)> progress_cb = nullptr,
                        std::atomic<bool>* stop_flag = nullptr);

    // Image processing helper for headless parallel scanning
    bool process_image_file(const std::string& filepath,
                            std::vector<WriteTask>& write_tasks,
                            Timer& timer, bool& should_skip);

private:
    std::shared_ptr<DatabaseEnvironment> environment_;
    bool is_open_ = false;
    std::atomic<bool> stop_processing_{false};

    void worker_thread(const std::vector<std::string>& files, size_t start_idx, size_t end_idx,
                       moodycamel::ConcurrentQueue<WriteTask>& write_queue,
                       Timer& timer, StatusReporter& reporter,
                       std::atomic<int>& processed_count, std::atomic<int>& skipped_count);

    void writer_thread(moodycamel::ConcurrentQueue<WriteTask>& write_queue,
                       std::atomic<bool>& workers_done,
                       Timer& timer, StatusReporter& reporter,
                       std::atomic<int>& write_count);
};
