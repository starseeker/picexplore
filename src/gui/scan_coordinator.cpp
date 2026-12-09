#include "scan_coordinator.h"
#include "../platform.h"
#include <filesystem>
#include <unordered_set>

namespace fs = std::filesystem;

ScanCoordinator::ScanCoordinator(const std::string& directory,
        moodycamel::ConcurrentQueue<UpdateEvent>& queue, const std::string& db_path, uint64_t session)
    : directory_(normalize_path(directory)), db_path_(db_path), update_queue_(queue, session, &stop_requested_) {}
ScanCoordinator::~ScanCoordinator() { stop(); }
void ScanCoordinator::start() {
    if (worker_.joinable()) return;
    stop_requested_ = false;
    worker_ = std::thread(&ScanCoordinator::run, this);
}
void ScanCoordinator::stop() {
    stop_requested_ = true;
    wake_.notify_all();
    if (worker_.joinable()) worker_.join();
}
void ScanCoordinator::request_rescan() {
    std::lock_guard<std::mutex> lock(mutex_);
    dirty_ = true;
    explicit_rescan_ = true;
    wake_.notify_one();
}
void ScanCoordinator::request_rename(const std::string& from, const std::string& to) {
    std::lock_guard<std::mutex> lock(mutex_);
    renames_.emplace_back(normalize_path(from), normalize_path(to));
    dirty_ = true;
    explicit_rescan_ = true;
    wake_.notify_one();
}
void ScanCoordinator::error(const std::string& message) {
    update_queue_.enqueue(UpdateEvent::make_message(UpdateEvent::Type::SCAN_ERROR, message));
}

void ScanCoordinator::rename(DatabaseManager& db, const std::string& from, const std::string& to) {
    std::vector<std::pair<std::string, Record>> moved;
    for (const auto& item : known_) {
        if (path_is_within(item.first, from)) moved.push_back(item);
    }
    for (const auto& item : moved) {
        const std::string target = to + item.first.substr(from.size());
        FileStamp stamp;
        // Ignore an obsolete rename hint if its destination was replaced again.
        const auto target_vp = parse_virtual_image_path(target);
        bool target_in_scope = path_is_within(target, directory_);
        if (!recursive_ && !has_explicit_files_) {
            const std::string& scope_path = target_vp.is_virtual ? target_vp.container_path : target;
            target_in_scope = (fs::path(scope_path).parent_path().lexically_normal().generic_string() == directory_);
        }
        if (!target_in_scope || !is_image_file(target) ||
            !read_file_stamp(target, stamp) || stamp.device != item.second.stamp.device ||
            stamp.inode != item.second.stamp.inode) continue;
        if (db.is_open()) {
            DatabaseManager::WriteTransaction tx(db);
            if (!tx || !tx.remove_file_record(item.first) || !tx.commit())
                error("Could not update the cache after a rename. Use File > Rescan to retry.");
        }
        if (has_explicit_files_) {
            for (auto& ef : explicit_files_) {
                if (ef == item.first) ef = target;
            }
        }
        known_.erase(item.first);
        known_[target] = item.second;
        known_[target].stamp.valid = false; // revalidate bytes, including simultaneous edits
        update_queue_.enqueue(UpdateEvent::make_image_renamed(item.first, target));
    }
    auto pdf_it = known_pdfs_.find(from);
    if (pdf_it != known_pdfs_.end()) {
        known_pdfs_[to] = std::move(pdf_it->second);
        known_pdfs_.erase(pdf_it);
    }
    auto djvu_it = known_djvus_.find(from);
    if (djvu_it != known_djvus_.end()) {
        known_djvus_[to] = std::move(djvu_it->second);
        known_djvus_.erase(djvu_it);
    }
    auto arc_it = known_archives_.find(from);
    if (arc_it != known_archives_.end()) {
        known_archives_[to] = std::move(arc_it->second);
        known_archives_.erase(arc_it);
    }
}

// Returns true if a short retry is useful (e.g. a file was still being written).
bool ScanCoordinator::reconcile(DatabaseManager& db) {
    std::unordered_set<std::string> seen;
    std::unordered_set<std::string> seen_pdfs;
    std::unordered_set<std::string> seen_djvus;
    std::unordered_set<std::string> seen_archives;
    std::vector<std::string> stale_db_paths;
    bool complete = true, retry = false;
    bool any_changes = !initial_db_reconciled_;
    std::unordered_multimap<std::string, std::string> identities;
    auto identity = [](const FileStamp& stamp) {
        return std::to_string(stamp.device) + ":" + std::to_string(stamp.inode);
    };
    for (const auto& item : known_) if (item.second.stamp.valid)
        identities.emplace(identity(item.second.stamp), item.first);

    struct UncachedFile {
        std::string path;
        FileStamp before;
        int width = 0;
        int height = 0;
        int64_t exif_timestamp = 0;
        bool identified = false;
    };
    std::vector<UncachedFile> uncached_batch;
    uncached_batch.reserve(256);

    constexpr size_t FAST_HEADER_PROBE_LIMIT = 512;
    constexpr uint64_t MAX_AUTO_SEQ_ARCHIVE_BYTES = 256ULL * 1024 * 1024;
    size_t uncached_regular_probed = 0;
    size_t batch_flushes = 0;
    auto current_batch_limit = [&]() -> size_t {
        if (batch_flushes == 0) return 16;
        if (batch_flushes == 1) return 64;
        return 256;
    };

    auto flush_header_batch = [&]() -> bool {
        if (uncached_batch.empty()) return true;
        if (stop_requested_) return false;
        ++batch_flushes;

        if (uncached_batch.size() == 1) {
            auto& item = uncached_batch[0];
            auto probe = probe_image(item.path);
            item.identified = bool(probe);
            item.width = probe.width;
            item.height = probe.height;
            item.exif_timestamp = probe.exif_timestamp;
        } else {
            const size_t num_workers = std::min<size_t>(WorkPermit::limit(), uncached_batch.size());
            std::atomic<size_t> next_idx{0};
            std::vector<std::thread> workers;
            workers.reserve(num_workers);
            for (size_t t = 0; t < num_workers; ++t) {
                workers.emplace_back([&]() {
                    while (!stop_requested_.load(std::memory_order_relaxed)) {
                        size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                        if (idx >= uncached_batch.size()) break;
                        auto& item = uncached_batch[idx];
                        auto probe = probe_image(item.path);
                        item.identified = bool(probe);
                        item.width = probe.width;
                        item.height = probe.height;
                        item.exif_timestamp = probe.exif_timestamp;
                    }
                });
            }
            for (auto& w : workers) {
                if (w.joinable()) w.join();
            }
        }

        if (stop_requested_) return false;

        for (auto& item : uncached_batch) {
            FileStamp after;
            if (!read_file_stamp(item.path, after) || item.before != after) {
                retry = true;
                continue;
            }
            auto known = known_.find(item.path);
            Record record;
            record.stamp = item.before;
            record.width = item.width;
            record.height = item.height;
            bool ok = item.identified && record.width > 0 && record.height > 0;
            if (!ok) {
                record.width = record.height = 0;
                int prev_fails = (known != known_.end() && known->second.stamp == item.before) ? known->second.fail_count : 0;
                record.fail_count = prev_fails + 1;
                if (record.fail_count < 3) {
                    retry = true;
                }
                if (record.fail_count == 1) {
                    error("Cannot identify " + item.path + ". The file may be incomplete or damaged; use File > Rescan to retry.");
                }
            }
            bool changed = known == known_.end() || known->second.stamp != item.before ||
                known->second.width != record.width || known->second.height != record.height;
            known_[item.path] = record;
            if (changed) {
                any_changes = true;
                auto event = UpdateEvent::make_image_discovered(item.path, "",
                    record.width, record.height, record.height > 0 ? double(record.width) / record.height : 1.0,
                    item.before.size, item.before.modified_ns / 1000000000,
                    ok ? ThumbQuality::NONE : ThumbQuality::FAILED);
                event.image.exif_timestamp = item.exif_timestamp;
                event.image.stamp = item.before;
                update_queue_.enqueue(std::move(event));
            }
        }
        uncached_batch.clear();
        return !stop_requested_;
    };

    auto process_file = [&](const std::string& path, bool is_explicit) -> bool {
        FileStamp before;
        if (read_file_stamp(path, before)) {
            seen.insert(path);
            auto known = known_.find(path);
            if (known == known_.end()) {
                const auto candidates = identities.equal_range(identity(before));
                for (auto candidate = candidates.first; candidate != candidates.second; ++candidate) {
                    FileStamp previous;
                    if (candidate->second != path && !read_file_stamp(candidate->second, previous) && errno == ENOENT) {
                        rename(db, candidate->second, path);
                        any_changes = true;
                        known = known_.find(path);
                        break;
                    }
                }
            }
            if (known != known_.end() && known->second.stamp == before &&
                (known->second.width > 0 || known->second.stat_deferred || known->second.fail_count >= 3)) {
                return true;
            }
            std::string cached_hash;
            ImageMetadata cached_meta{};
            int best_thumb_size = 0;
            bool had_stale = false;
            if (db.is_open() && db.get_cached_file_record(path, before, cached_hash, cached_meta, best_thumb_size, &had_stale)) {
                Record record;
                record.stamp = before;
                record.hash = cached_hash;
                record.width = cached_meta.orig_width;
                record.height = cached_meta.orig_height;
                bool changed = known == known_.end() || known->second.stamp != before ||
                    known->second.width != record.width || known->second.hash != record.hash;
                known_[path] = record;
                if (changed) {
                    any_changes = true;
                    auto event = UpdateEvent::make_image_discovered(path, record.hash,
                        record.width, record.height, record.height > 0 ? double(record.width) / record.height : 1.0,
                        before.size, before.modified_ns / 1000000000,
                        best_thumb_size > 0 ? canonical_thumb_quality(best_thumb_size) : ThumbQuality::NONE);
                    event.image.exif_timestamp = cached_meta.exif_timestamp;
                    event.image.stamp = before;
                    update_queue_.enqueue(std::move(event));
                }
                return true;
            }
            if (had_stale) {
                stale_db_paths.push_back(path);
            }
            // On huge cold volumes (>512 uncached files), switch to stat-first discovery so
            // slow spinning HDDs aren't stalled opening 100k+ files before showing the tree.
            // Exact dimensions are backfilled automatically when ThumbnailPipeline decodes visible items.
            if (!is_explicit && uncached_regular_probed >= FAST_HEADER_PROBE_LIMIT) {
                Record record;
                record.stamp = before;
                record.width = 0;
                record.height = 0;
                record.stat_deferred = true;
                const bool changed = known == known_.end() || known->second.stamp != before;
                known_[path] = record;
                if (changed) {
                    any_changes = true;
                    auto event = UpdateEvent::make_image_discovered(path, "", 0, 0, 1.0,
                        before.size, before.modified_ns / 1000000000, ThumbQuality::NONE);
                    event.image.stamp = before;
                    update_queue_.enqueue(std::move(event));
                }
                return true;
            }
            ++uncached_regular_probed;
            uncached_batch.push_back(UncachedFile{path, before});
            if (uncached_batch.size() >= current_batch_limit()) {
                return flush_header_batch();
            }
        } else if (!is_explicit || errno != ENOENT) {
            // A failed stat (other than ENOENT for an explicit target) is not proof of deletion.
            seen.insert(path);
            retry = true;
        }
        return true;
    };

    auto process_pdf = [&](const std::string& pdf_path, bool is_explicit) -> bool {
        if (!include_pdfs_) return true;
        FileStamp before;
        if (!read_file_stamp(pdf_path, before)) {
            if (!is_explicit || errno != ENOENT) {
                seen_pdfs.insert(pdf_path);
                auto pit = known_pdfs_.find(pdf_path);
                if (pit != known_pdfs_.end()) {
                    for (const auto& d : pit->second.images) {
                        seen.insert(make_virtual_pdf_path(pdf_path, d.page, d.obj_num, d.ext));
                    }
                }
                retry = true;
            }
            return true;
        }

        seen_pdfs.insert(pdf_path);
        auto pit = known_pdfs_.find(pdf_path);
        if (pit == known_pdfs_.end() || pit->second.stamp != before) {
            CachedPdfContainer cached;
            if (db.is_open() && db.get_pdf_container(pdf_path, cached) && cached.stamp == before) {
                known_pdfs_[pdf_path] = PdfRecord{before, std::move(cached.images)};
            } else {
                std::vector<PdfImageDescriptor> descs;
                std::string pdf_err;
                bool ok = default_pdf_image_provider().list_images(pdf_path, descs, 64, &pdf_err, &stop_requested_);
                if (stop_requested_) return false;
                FileStamp after;
                if (!read_file_stamp(pdf_path, after) || after != before) {
                    retry = true;
                    return true;
                }
                if (ok && db.is_open()) {
                    db.store_pdf_container(pdf_path, before, descs);
                }
                known_pdfs_[pdf_path] = PdfRecord{before, std::move(descs)};
            }
            pit = known_pdfs_.find(pdf_path);
        }

        for (const auto& d : pit->second.images) {
            if (stop_requested_) return false;
            const std::string vpath = make_virtual_pdf_path(pdf_path, d.page, d.obj_num, d.ext);
            seen.insert(vpath);

            auto known = known_.find(vpath);
            if (known != known_.end() && known->second.stamp == before &&
                known->second.width == d.width && known->second.height == d.height &&
                d.width > 0 && d.height > 0) {
                continue;
            }

            std::string cached_hash;
            ImageMetadata cached_meta{};
            int best_thumb_size = 0;
            bool had_stale = false;
            const bool db_hit = db.is_open() &&
                db.get_cached_file_record(vpath, before, cached_hash, cached_meta, best_thumb_size, &had_stale);
            if (!db_hit && had_stale) {
                stale_db_paths.push_back(vpath);
            }

            Record record;
            record.stamp = before;
            record.hash = db_hit ? cached_hash : "";
            record.width = d.width;
            record.height = d.height;
            const bool changed = known == known_.end() || known->second.stamp != before ||
                known->second.width != record.width || known->second.height != record.height ||
                known->second.hash != record.hash;
            known_[vpath] = record;
            if (changed) {
                any_changes = true;
                const uint64_t display_size = d.encoded_size > 0 ? d.encoded_size : before.size;
                auto event = UpdateEvent::make_image_discovered(
                    vpath, record.hash, record.width, record.height,
                    record.height > 0 ? double(record.width) / record.height : 1.0,
                    display_size, before.modified_ns / 1000000000,
                    (db_hit && best_thumb_size > 0) ? canonical_thumb_quality(best_thumb_size) : ThumbQuality::NONE);
                event.image.stamp = before;
                update_queue_.enqueue(std::move(event));
            }
        }
        return !stop_requested_;
    };

    auto process_djvu = [&](const std::string& djvu_path, bool is_explicit) -> bool {
        FileStamp before;
        if (!read_file_stamp(djvu_path, before)) {
            if (!is_explicit || errno != ENOENT) {
                seen_djvus.insert(djvu_path);
                auto dit = known_djvus_.find(djvu_path);
                if (dit != known_djvus_.end()) {
                    for (const auto& p : dit->second.pages) {
                        seen.insert(make_virtual_djvu_path(djvu_path, p.page));
                    }
                }
                retry = true;
            }
            return true;
        }

        seen_djvus.insert(djvu_path);
        auto dit = known_djvus_.find(djvu_path);
        if (dit == known_djvus_.end() || dit->second.stamp != before) {
            CachedDjvuContainer cached;
            if (db.is_open() && db.get_djvu_container(djvu_path, cached) && cached.stamp == before) {
                known_djvus_[djvu_path] = DjvuRecord{before, std::move(cached.pages), std::move(cached.indirect_siblings)};
            } else {
                std::vector<DjvuPageDescriptor> pages;
                std::vector<std::string> siblings;
                bool ok = default_djvu_image_provider().list_pages(djvu_path, pages, &stop_requested_, &siblings);
                if (stop_requested_) return false;
                FileStamp after;
                if (!read_file_stamp(djvu_path, after) || after != before) {
                    retry = true;
                    return true;
                }
                if (ok && db.is_open()) {
                    db.store_djvu_container(djvu_path, before, pages, siblings);
                }
                known_djvus_[djvu_path] = DjvuRecord{before, std::move(pages), std::move(siblings)};
            }
            dit = known_djvus_.find(djvu_path);
        }

        for (const auto& p : dit->second.pages) {
            if (stop_requested_) return false;
            const std::string vpath = make_virtual_djvu_path(djvu_path, p.page);
            seen.insert(vpath);

            auto known = known_.find(vpath);
            if (known != known_.end() && known->second.stamp == before &&
                known->second.width == p.width && known->second.height == p.height &&
                p.width > 0 && p.height > 0) {
                continue;
            }

            std::string cached_hash;
            ImageMetadata cached_meta{};
            int best_thumb_size = 0;
            bool had_stale = false;
            const bool db_hit = db.is_open() &&
                db.get_cached_file_record(vpath, before, cached_hash, cached_meta, best_thumb_size, &had_stale);
            if (!db_hit && had_stale) {
                stale_db_paths.push_back(vpath);
            }

            Record record;
            record.stamp = before;
            record.hash = db_hit ? cached_hash : "";
            record.width = p.width;
            record.height = p.height;
            const bool changed = known == known_.end() || known->second.stamp != before ||
                known->second.width != record.width || known->second.height != record.height ||
                known->second.hash != record.hash;
            known_[vpath] = record;
            if (changed) {
                any_changes = true;
                const uint64_t display_size = p.encoded_size > 0 ? p.encoded_size : before.size;
                auto event = UpdateEvent::make_image_discovered(
                    vpath, record.hash, record.width, record.height,
                    record.height > 0 ? double(record.width) / record.height : 1.0,
                    display_size, before.modified_ns / 1000000000,
                    (db_hit && best_thumb_size > 0) ? canonical_thumb_quality(best_thumb_size) : ThumbQuality::NONE);
                event.image.stamp = before;
                update_queue_.enqueue(std::move(event));
            }
        }
        return !stop_requested_;
    };

    auto container_enabled = [&](ContainerKind ck) -> bool {
        if (ck == ContainerKind::Djvu) return true;
        if (ck == ContainerKind::Pdf) return include_pdfs_;
        if (ck == ContainerKind::OfficeZip || ck == ContainerKind::LegacyDoc) return include_office_;
        if (ck == ContainerKind::Archive) return include_archives_;
        return false;
    };

    auto process_archive = [&](const std::string& arc_path, bool is_explicit) -> bool {
        const ContainerKind ck = classify_container_file(arc_path);
        if (!container_enabled(ck)) return true;

        FileStamp before;
        if (!read_file_stamp(arc_path, before)) {
            if (!is_explicit || errno != ENOENT) {
                seen_archives.insert(arc_path);
                auto ait = known_archives_.find(arc_path);
                if (ait != known_archives_.end()) {
                    for (const auto& d : ait->second.images) {
                        seen.insert(make_virtual_archive_path(arc_path, d.member_path));
                    }
                }
                retry = true;
            }
            return true;
        }

        seen_archives.insert(arc_path);
        auto ait = known_archives_.find(arc_path);
        if (ait == known_archives_.end() || ait->second.stamp != before) {
            CachedArchiveContainer cached;
            if (db.is_open() && db.get_archive_container(arc_path, cached) && cached.stamp == before) {
                known_archives_[arc_path] = ArchiveRecord{before, std::move(cached.images)};
            } else {
                std::vector<ArchiveImageDescriptor> descs;
                std::string arc_err;
                bool ok = default_archive_image_provider().list_images(arc_path, descs, &stop_requested_, &arc_err);
                if (stop_requested_) return false;
                FileStamp after;
                if (!read_file_stamp(arc_path, after) || after != before) {
                    retry = true;
                    return true;
                }
                if (ok && db.is_open()) {
                    db.store_archive_container(arc_path, before, descs);
                }
                known_archives_[arc_path] = ArchiveRecord{before, std::move(descs)};
            }
            ait = known_archives_.find(arc_path);
        }

        for (const auto& d : ait->second.images) {
            if (stop_requested_) return false;
            const std::string vpath = make_virtual_archive_path(arc_path, d.member_path);
            seen.insert(vpath);

            auto known = known_.find(vpath);
            if (known != known_.end() && known->second.stamp == before &&
                (known->second.width > 0 || known->second.fail_count >= 3)) {
                continue;
            }

            std::string cached_hash;
            ImageMetadata cached_meta{};
            int best_thumb_size = 0;
            bool had_stale = false;
            const bool db_hit = db.is_open() &&
                db.get_cached_file_record(vpath, before, cached_hash, cached_meta, best_thumb_size, &had_stale);
            if (db_hit) {
                Record record;
                record.stamp = before;
                record.hash = cached_hash;
                record.width = cached_meta.orig_width;
                record.height = cached_meta.orig_height;
                const bool changed = known == known_.end() || known->second.stamp != before ||
                    known->second.width != record.width || known->second.hash != record.hash;
                known_[vpath] = record;
                if (changed) {
                    any_changes = true;
                    const uint64_t display_size = d.uncompressed_size > 0 ? d.uncompressed_size : before.size;
                    auto event = UpdateEvent::make_image_discovered(
                        vpath, record.hash, record.width, record.height,
                        record.height > 0 ? double(record.width) / record.height : 1.0,
                        display_size, before.modified_ns / 1000000000,
                        best_thumb_size > 0 ? canonical_thumb_quality(best_thumb_size) : ThumbQuality::NONE);
                    event.image.stamp = before;
                    update_queue_.enqueue(std::move(event));
                }
                continue;
            }
            if (had_stale) {
                stale_db_paths.push_back(vpath);
            }

            if (d.width > 0 && d.height > 0) {
                Record record;
                record.stamp = before;
                record.width = d.width;
                record.height = d.height;
                const bool changed = known == known_.end() || known->second.stamp != before ||
                    known->second.width != record.width || known->second.height != record.height;
                known_[vpath] = record;
                if (changed) {
                    any_changes = true;
                    const uint64_t display_size = d.uncompressed_size > 0 ? d.uncompressed_size : before.size;
                    auto event = UpdateEvent::make_image_discovered(
                        vpath, "", record.width, record.height,
                        double(record.width) / record.height,
                        display_size, before.modified_ns / 1000000000,
                        ThumbQuality::NONE);
                    event.image.stamp = before;
                    update_queue_.enqueue(std::move(event));
                }
            } else if (!is_explicit && uncached_regular_probed >= FAST_HEADER_PROBE_LIMIT) {
                Record record;
                record.stamp = before;
                record.stat_deferred = true;
                const bool changed = known == known_.end() || known->second.stamp != before;
                known_[vpath] = record;
                if (changed) {
                    any_changes = true;
                    const uint64_t display_size = d.uncompressed_size > 0 ? d.uncompressed_size : before.size;
                    auto event = UpdateEvent::make_image_discovered(
                        vpath, "", 0, 0, 1.0,
                        display_size, before.modified_ns / 1000000000, ThumbQuality::NONE);
                    event.image.stamp = before;
                    update_queue_.enqueue(std::move(event));
                }
            } else {
                ++uncached_regular_probed;
                uncached_batch.push_back(UncachedFile{vpath, before});
                if (uncached_batch.size() >= current_batch_limit()) {
                    if (!flush_header_batch()) return false;
                }
            }
        }
        return !stop_requested_;
    };

    // Prioritize:
    //  1. Regular uncompressed images (immediate)
    //  2. Documents (PDF + Office/EPUB ZIP, smallest first; LegacyDoc next)
    //  3. Generic archives LAST (.zip/.cbz first, then sequential .tar.*/.7z, smallest first)
    struct DeferredContainer {
        std::string path;
        ContainerKind kind = ContainerKind::NotContainer;
        bool is_explicit = false;
        uint64_t size = 0;
    };
    std::vector<DeferredContainer> deferred_docs;
    std::vector<DeferredContainer> deferred_legacy_docs;
    std::vector<DeferredContainer> deferred_zip_archives;
    std::vector<DeferredContainer> deferred_seq_archives;

    auto enqueue_container = [&](const std::string& cpath, ContainerKind ck, bool is_explicit) {
        if (!container_enabled(ck)) return;
        FileStamp st;
        uint64_t sz = read_file_stamp(cpath, st) ? st.size : 0;
        if (ck == ContainerKind::Pdf || ck == ContainerKind::Djvu || ck == ContainerKind::OfficeZip) {
            deferred_docs.push_back(DeferredContainer{cpath, ck, is_explicit, sz});
        } else if (ck == ContainerKind::LegacyDoc) {
            deferred_legacy_docs.push_back(DeferredContainer{cpath, ck, is_explicit, sz});
        } else if (ck == ContainerKind::Archive) {
            if (is_sequential_archive_file(cpath)) {
                // Avoid stalling background scans on giant multi-GB backup tarballs unless explicitly targeted.
                if (!is_explicit && sz > MAX_AUTO_SEQ_ARCHIVE_BYTES) return;
                deferred_seq_archives.push_back(DeferredContainer{cpath, ck, is_explicit, sz});
            } else {
                deferred_zip_archives.push_back(DeferredContainer{cpath, ck, is_explicit, sz});
            }
        }
    };

    auto process_image_or_multitiff = [&](const std::string& p, bool is_explicit) -> bool {
        if (!parse_virtual_image_path(p).is_virtual && is_tiff_file(p)) {
            const int npages = count_tiff_pages(p);
            if (npages > 1) {
                for (int pg = 1; pg <= npages; ++pg) {
                    if (stop_requested_) return false;
                    if (!process_file(make_virtual_tiff_path(p, pg), is_explicit)) return false;
                }
                return true;
            }
        }
        return process_file(p, is_explicit);
    };

    size_t found = 0;
    if (has_explicit_files_) {
        for (const auto& raw_path : explicit_files_) {
            if (stop_requested_) break;
            const std::string path = normalize_path(raw_path);
            if (!is_cache_or_db_path(path, db_path_)) {
                if (is_image_file(path)) {
                    if (!process_image_or_multitiff(path, true)) break;
                } else {
                    const ContainerKind ck = classify_container_file(path);
                    if (ck != ContainerKind::NotContainer) enqueue_container(path, ck, true);
                }
            }
            if (++found % 1000 == 0) update_queue_.enqueue(UpdateEvent::make_scan_progress(static_cast<int>(found)));
        }
    } else {
        // Iterative platform::read_directory() traversal:
        // - Zero std::filesystem::path allocations per file
        // - Continues scanning readable sibling folders when one subdirectory fails with permission errors
        std::vector<std::string> dir_stack;
        dir_stack.push_back(directory_);
        std::vector<platform::DirEntry> dir_entries;

        while (!dir_stack.empty() && !stop_requested_) {
            std::string cur_dir = std::move(dir_stack.back());
            dir_stack.pop_back();

            const platform::DirReadStatus status = platform::read_directory(cur_dir, dir_entries);
            if (status != platform::DirReadStatus::OK) {
                if (cur_dir == directory_ && status == platform::DirReadStatus::NOT_FOUND) {
                    // Root directory itself is gone; confirmed absence.
                } else {
                    complete = false;
                    if (!reported_dir_error_) {
                        reported_dir_error_ = true;
                        const std::string reason = (status == platform::DirReadStatus::PERMISSION_DENIED)
                            ? "Permission denied"
                            : "Unable to read directory";
                        error("Cannot read " + cur_dir + ": " + reason +
                              ". Existing images have been kept; use File > Rescan to retry.");
                    }
                }
                continue;
            }

            const bool cur_has_slash = (!cur_dir.empty() && (cur_dir.back() == '/' || cur_dir.back() == '\\'));
            for (const auto& ent : dir_entries) {
                if (stop_requested_) break;

                std::string child;
                child.reserve(cur_dir.size() + 1 + ent.name.size());
                child.append(cur_dir);
                if (!cur_has_slash) child.push_back('/');
                child.append(ent.name);

                bool is_dir = false;
                bool is_reg = false;
                if (ent.type_known) {
                    if (ent.is_dir) {
                        is_dir = true;
                    } else if (ent.is_reg) {
                        is_reg = true;
                    } else if (ent.is_symlink) {
                        std::error_code ec;
                        if (fs::is_regular_file(child, ec) && !ec) is_reg = true;
                    }
                } else {
                    std::error_code ec;
                    fs::file_status st = fs::symlink_status(child, ec);
                    if (!ec) {
                        if (fs::is_directory(st)) is_dir = true;
                        else if (fs::is_regular_file(st)) is_reg = true;
                        else if (fs::is_symlink(st)) {
                            std::error_code tec;
                            if (fs::is_regular_file(child, tec) && !tec) is_reg = true;
                        }
                    } else {
                        complete = false;
                    }
                }

                if (is_cache_or_db_path(child, db_path_)) {
                    continue;
                }

                if (is_dir) {
                    if (recursive_ && !is_ignored_directory_name(ent.name)) {
                        dir_stack.push_back(std::move(child));
                    }
                } else if (is_reg) {
                    if (is_image_file(child)) {
                        if (!process_image_or_multitiff(child, false)) {
                            break;
                        }
                    } else {
                        const ContainerKind ck = classify_container_file(child);
                        if (ck != ContainerKind::NotContainer) enqueue_container(child, ck, false);
                    }
                }

                if (++found % 1000 == 0) {
                    update_queue_.enqueue(UpdateEvent::make_scan_progress(static_cast<int>(found)));
                }
            }
        }
    }

    // Phase 1 complete: flush all regular uncompressed images before opening containers.
    if (!flush_header_batch() || stop_requested_) return false;

    auto by_size_asc = [](const DeferredContainer& a, const DeferredContainer& b) {
        return a.size < b.size;
    };

    // Phase 2: Documents (PDF + DjVu + Office/EPUB ZIP, then LegacyDocs), smallest first.
    // Pre-resolve indirect DjVu sibling files so standalone pages owned by an indirect DJVM aren't duplicated.
    std::unordered_set<std::string> owned_djvu_siblings;
    for (const auto& c : deferred_docs) {
        if (stop_requested_) return false;
        if (c.kind != ContainerKind::Djvu) continue;
        FileStamp st;
        if (!read_file_stamp(c.path, st)) continue;
        auto dit = known_djvus_.find(c.path);
        if (dit == known_djvus_.end() || dit->second.stamp != st) {
            CachedDjvuContainer cached;
            if (db.is_open() && db.get_djvu_container(c.path, cached) && cached.stamp == st) {
                known_djvus_[c.path] = DjvuRecord{st, std::move(cached.pages), std::move(cached.indirect_siblings)};
            } else {
                std::vector<DjvuPageDescriptor> pages;
                std::vector<std::string> siblings;
                bool ok = default_djvu_image_provider().list_pages(c.path, pages, &stop_requested_, &siblings);
                if (stop_requested_) return false;
                FileStamp after;
                if (read_file_stamp(c.path, after) && after == st) {
                    if (ok && db.is_open()) db.store_djvu_container(c.path, st, pages, siblings);
                    known_djvus_[c.path] = DjvuRecord{st, std::move(pages), std::move(siblings)};
                }
            }
            dit = known_djvus_.find(c.path);
        }
        if (dit != known_djvus_.end()) {
            for (const auto& sib : dit->second.indirect_siblings) {
                owned_djvu_siblings.insert(sib);
            }
        }
    }

    std::sort(deferred_docs.begin(), deferred_docs.end(), by_size_asc);
    for (const auto& c : deferred_docs) {
        if (stop_requested_) return false;
        if (c.kind == ContainerKind::Pdf) {
            if (!process_pdf(c.path, c.is_explicit)) return false;
        } else if (c.kind == ContainerKind::Djvu) {
            if (owned_djvu_siblings.count(c.path)) continue;
            if (!process_djvu(c.path, c.is_explicit)) return false;
        } else {
            if (!process_archive(c.path, c.is_explicit)) return false;
        }
    }
    if (!flush_header_batch() || stop_requested_) return false;

    std::sort(deferred_legacy_docs.begin(), deferred_legacy_docs.end(), by_size_asc);
    for (const auto& c : deferred_legacy_docs) {
        if (stop_requested_) return false;
        if (!process_archive(c.path, c.is_explicit)) return false;
    }
    if (!flush_header_batch() || stop_requested_) return false;

    // Phase 3: Generic archives LAST (random-access .zip/.cbz, then sequential .tar.*/.7z), smallest first.
    std::sort(deferred_zip_archives.begin(), deferred_zip_archives.end(), by_size_asc);
    for (const auto& c : deferred_zip_archives) {
        if (stop_requested_) return false;
        if (!process_archive(c.path, c.is_explicit)) return false;
    }
    if (!flush_header_batch() || stop_requested_) return false;

    std::sort(deferred_seq_archives.begin(), deferred_seq_archives.end(), by_size_asc);
    for (const auto& c : deferred_seq_archives) {
        if (stop_requested_) return false;
        if (!process_archive(c.path, c.is_explicit)) return false;
    }
    if (!flush_header_batch() || stop_requested_) return false;
    std::vector<std::string> deleted_paths;
    if (complete) {
        // Include persisted paths on first scan, but never display them without validation.
        std::unordered_set<std::string> candidates;
        for (const auto& item : known_) candidates.insert(item.first);
        if (db.is_open() && !has_explicit_files_ && !initial_db_reconciled_) {
            for (const auto& image : db.get_images_for_directory(directory_)) {
                const auto vp = parse_virtual_image_path(image.path);
                if (vp.is_virtual && !container_enabled(vp.kind)) continue;
                if (!recursive_) {
                    const std::string& scope_path = vp.is_virtual ? vp.container_path : image.path;
                    if (fs::path(scope_path).parent_path().lexically_normal().generic_string() != directory_) {
                        continue;
                    }
                }
                candidates.insert(image.path);
            }
            initial_db_reconciled_ = true;
        }
        for (auto it = known_pdfs_.begin(); it != known_pdfs_.end(); ) {
            if (!seen_pdfs.count(it->first)) it = known_pdfs_.erase(it);
            else ++it;
        }
        for (auto it = known_djvus_.begin(); it != known_djvus_.end(); ) {
            if (!seen_djvus.count(it->first)) it = known_djvus_.erase(it);
            else ++it;
        }
        for (auto it = known_archives_.begin(); it != known_archives_.end(); ) {
            if (!seen_archives.count(it->first)) it = known_archives_.erase(it);
            else ++it;
        }
        for (const auto& path : candidates) {
            if (!seen.count(path)) {
                deleted_paths.push_back(path);
            }
        }
    }
    if (db.is_open() && (!stale_db_paths.empty() || !deleted_paths.empty())) {
        DatabaseManager::WriteTransaction tx(db);
        bool ok = static_cast<bool>(tx);
        for (const auto& path : stale_db_paths) {
            if (ok && !tx.remove_file_record(path)) ok = false;
        }
        for (const auto& path : deleted_paths) {
            // Do not erase cached virtual container records merely because the user toggled that container type off.
            const auto vp = parse_virtual_image_path(path);
            if (vp.is_virtual && !container_enabled(vp.kind)) continue;
            if (ok && !tx.remove_file_record(path)) ok = false;
        }
        if (!ok || !tx.commit()) {
            error("Could not remove a stale cache record. Use File > Rescan to retry.");
        }
    }
    for (const auto& path : deleted_paths) {
        if (known_.erase(path)) {
            any_changes = true;
            update_queue_.enqueue(UpdateEvent::make_image_deleted(path));
        }
    }
    update_queue_.enqueue(UpdateEvent::make_scan_complete(any_changes));
    return retry;
}

void ScanCoordinator::run() {
    DatabaseManager db;
    if (!db_path_.empty() && !db.open(db_path_)) error("Could not open the image cache. Check permissions and use File > Rescan to retry.");
    unsigned retries = 0;
    auto t0 = std::chrono::steady_clock::now();
    bool retry = reconcile(db);
    auto last_reconcile_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    while (!stop_requested_) {
        std::vector<std::pair<std::string, std::string>> renames;
        bool was_explicit = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            // Adapt periodic background reconcile interval to drive speed so large slow
            // backup volumes go idle after scanning instead of re-walking every 30s.
            const int64_t adaptive_ms = std::clamp<int64_t>(last_reconcile_ms * 20, 30000, 600000);
            const auto delay = retry && retries < 3
                ? std::chrono::milliseconds(250 << retries++)
                : std::chrono::milliseconds(adaptive_ms);
            wake_.wait_for(lock, delay, [this] { return stop_requested_ || dirty_; });
            if (stop_requested_) break;
            if (dirty_) {
                // Coalesce bursts, with a fixed maximum latency even under constant activity.
                wake_.wait_for(lock, std::chrono::milliseconds(150), [this] { return stop_requested_.load(); });
                retries = 0;
            }
            dirty_ = false;
            was_explicit = explicit_rescan_;
            explicit_rescan_ = false;
            renames.swap(renames_);
        }
        if (was_explicit) {
            reported_dir_error_ = false;
        }
        for (const auto& item : renames) rename(db, item.first, item.second);
        t0 = std::chrono::steady_clock::now();
        retry = reconcile(db);
        last_reconcile_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
    }
}
