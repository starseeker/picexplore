#include "catalog_session.h"
#include "../utils.h"
#include <filesystem>
#include <set>

namespace fs = std::filesystem;

void CatalogSession::start(const Config& cfg,
                           uint64_t session_id,
                           const ImageStore& existing_store,
                           moodycamel::ConcurrentQueue<UpdateEvent>& queue,
                           std::string* error_out) {
    stop();

    db_ = std::make_unique<DatabaseManager>();
    if (!db_->open(cfg.db_path) && error_out) {
        *error_out = "Could not open the image cache. Check its location and permissions, then rescan.";
    }

    full_res_ = std::make_unique<FullResLoader>(queue, session_id);
    tiles_ = std::make_unique<TileManager>(queue, session_id);
    tiles_->init(cfg.cache_dir);
    tiles_->set_disk_cache_quota_bytes(cfg.tile_cache_max_bytes);

    pipeline_ = std::make_unique<ThumbnailPipeline>(queue, cfg.db_path, session_id);
    pipeline_->start(WorkPermit::limit());

    watcher_ = create_platform_file_watcher();
    watcher_->set_recursive(cfg.recursive && !cfg.has_explicit_files);
    if (cfg.has_explicit_files) {
        std::set<std::string> parent_dirs;
        for (const auto& f : cfg.explicit_files) {
            parent_dirs.insert(fs::path(f).parent_path().lexically_normal().string());
        }
        watcher_->set_watch_directories(std::vector<std::string>(parent_dirs.begin(), parent_dirs.end()));
    }
    watcher_->start(cfg.directory, queue, session_id);

    scanner_ = std::make_unique<ScanCoordinator>(cfg.directory, queue, cfg.db_path, session_id);
    scanner_->set_recursive(cfg.recursive);
    scanner_->set_include_pdfs(cfg.include_pdfs);
    scanner_->set_include_office(cfg.include_office);
    scanner_->set_include_archives(cfg.include_archives);
    if (cfg.has_explicit_files) {
        scanner_->set_explicit_files(cfg.explicit_files);
    }
    for (auto id : existing_store.order()) {
        scanner_->track_existing(existing_store.get(id).filepath);
    }
    scanner_->start();
    active_ = true;
}

void CatalogSession::stop() {
    watcher_.reset();
    tiles_.reset();
    full_res_.reset();
    pipeline_.reset();
    scanner_.reset();
    db_.reset();
    active_ = false;
}
