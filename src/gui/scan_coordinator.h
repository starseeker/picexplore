#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_map>
#include "update_events.h"
#include "../database.h"
#include "../djvu_image_reader.h"

// The sole producer of catalog changes. File notifications request reconciliation;
// they never directly mutate the catalog or durable path records.
class ScanCoordinator {
public:
    ScanCoordinator(const std::string& directory,
                    moodycamel::ConcurrentQueue<UpdateEvent>& update_queue,
                    const std::string& db_path = "", uint64_t session = 0);
    ~ScanCoordinator();
    // Seed the UI's retained paths before restarting a session, including paths
    // that disappeared while the old session was stopping.
    void track_existing(const std::string& path) { if (!worker_.joinable()) known_.emplace(path, Record{}); }
    void set_recursive(bool recursive) { if (!worker_.joinable()) recursive_ = recursive; }
    void set_include_pdfs(bool include_pdfs) { if (!worker_.joinable()) include_pdfs_ = include_pdfs; }
    void set_include_office(bool include_office) { if (!worker_.joinable()) include_office_ = include_office; }
    void set_include_archives(bool include_archives) { if (!worker_.joinable()) include_archives_ = include_archives; }
    void set_explicit_files(std::vector<std::string> files) {
        if (!worker_.joinable()) {
            has_explicit_files_ = true;
            explicit_files_ = std::move(files);
        }
    }
    void start();
    void stop();
    void request_rescan();
    void request_rename(const std::string& from, const std::string& to);

private:
    struct Record {
        FileStamp stamp;
        std::string hash;
        int width = 0, height = 0;
        int fail_count = 0;
        bool stat_deferred = false;
    };
    struct PdfRecord {
        FileStamp stamp;
        std::vector<PdfImageDescriptor> images;
    };
    struct DjvuRecord {
        FileStamp stamp;
        std::vector<DjvuPageDescriptor> pages;
        std::vector<std::string> indirect_siblings;
    };
    struct ArchiveRecord {
        FileStamp stamp;
        std::vector<ArchiveImageDescriptor> images;
    };
    std::string directory_, db_path_;
    EventPublisher update_queue_;
    std::thread worker_;
    std::atomic<bool> stop_requested_{false};
    std::mutex mutex_;
    std::condition_variable wake_;
    bool dirty_ = false;
    bool explicit_rescan_ = false;
    bool recursive_ = true;
    bool include_pdfs_ = true;
    bool include_office_ = true;
    bool include_archives_ = true;
    bool has_explicit_files_ = false;
    bool initial_db_reconciled_ = false;
    bool reported_dir_error_ = false;
    std::vector<std::string> explicit_files_;
    std::vector<std::pair<std::string, std::string>> renames_;
    std::unordered_map<std::string, Record> known_;
    std::unordered_map<std::string, PdfRecord> known_pdfs_;
    std::unordered_map<std::string, DjvuRecord> known_djvus_;
    std::unordered_map<std::string, ArchiveRecord> known_archives_;
    void run();
    bool reconcile(DatabaseManager& db);
    void rename(DatabaseManager& db, const std::string& from, const std::string& to);
    void error(const std::string& message);
};
