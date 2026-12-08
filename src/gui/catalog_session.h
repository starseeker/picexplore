#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "../database.h"
#include "file_watcher.h"
#include "full_res_loader.h"
#include "image_store.h"
#include "scan_coordinator.h"
#include "thumbnail_pipeline.h"
#include "tile_manager.h"
#include "update_events.h"

// Owns the lifecycle of all background directory services (LMDB handle,
// filesystem watcher, scanner, thumbnail pipeline, full-res loader, and tile manager)
// ensuring producers stop cleanly before the database and event queue disappear.
class CatalogSession {
public:
    struct Config {
        std::string directory;
        std::string db_path;
        std::string cache_dir;
        bool recursive = true;
        bool include_pdfs = true;
        bool include_office = true;
        bool include_archives = true;
        bool has_explicit_files = false;
        std::vector<std::string> explicit_files;
        uint64_t tile_cache_max_bytes = 4096ULL * 1024 * 1024;
    };

    CatalogSession() = default;
    ~CatalogSession() { stop(); }

    CatalogSession(const CatalogSession&) = delete;
    CatalogSession& operator=(const CatalogSession&) = delete;

    // Starts all background workers for the given directory. Returns any startup
    // diagnostic message (e.g. cache database open failure) via error_out.
    void start(const Config& cfg,
               uint64_t session_id,
               const ImageStore& existing_store,
               moodycamel::ConcurrentQueue<UpdateEvent>& queue,
               std::string* error_out = nullptr);

    void stop();

    bool active() const { return active_; }

    DatabaseManager* db() const { return db_.get(); }
    ScanCoordinator* scanner() const { return scanner_.get(); }
    ThumbnailPipeline* pipeline() const { return pipeline_.get(); }
    FullResLoader* full_res() const { return full_res_.get(); }
    TileManager* tiles() const { return tiles_.get(); }
    FileWatcher* watcher() const { return watcher_.get(); }

private:
    bool active_ = false;
    // Declaration order matters: workers are destroyed before db_.
    std::unique_ptr<DatabaseManager> db_;
    std::unique_ptr<ScanCoordinator> scanner_;
    std::unique_ptr<ThumbnailPipeline> pipeline_;
    std::unique_ptr<FullResLoader> full_res_;
    std::unique_ptr<TileManager> tiles_;
    std::unique_ptr<FileWatcher> watcher_;
};
