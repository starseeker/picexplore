#include "thumbnail_pipeline.h"
#include <filesystem>
#include "../third_party/stb/stb_image.h"
#include "../third_party/stb/stb_image_resize2.h"
#include "../platform.h"
#include "../utils.h"
#include <algorithm>
#include <cmath>
#include <iostream>

ThumbnailPipeline::ThumbnailPipeline(moodycamel::ConcurrentQueue<UpdateEvent>& update_queue,
                                     const std::string& db_path, uint64_t session)
    : update_queue_(update_queue, session, &stop_requested_), db_path_(db_path), stop_requested_(false) {
    if (!db_path_.empty()) {
        if (!db_.open(db_path_)) {
            update_queue_.enqueue(UpdateEvent::make_message(UpdateEvent::Type::DATABASE_ERROR,
                "Could not open the thumbnail cache. Check its location and permissions, then rescan."));
        }
    }
}

ThumbnailPipeline::~ThumbnailPipeline() {
    stop();
}

void ThumbnailPipeline::start(int num_workers) {
    stop_requested_ = false;
    if (!workers_.empty()) return;
    if (db_.is_open() && !db_writer_.joinable()) {
        db_writer_stop_ = false;
        db_writer_ = std::thread(&ThumbnailPipeline::db_writer_thread, this);
    }
    for (int i = 0; i < num_workers; ++i) {
        workers_.emplace_back(&ThumbnailPipeline::worker_thread, this);
    }
}

void ThumbnailPipeline::stop() {
    stop_requested_ = true;
    wake_cv_.notify_all();
    db_write_cv_.notify_all();
    for (auto& w : workers_) {
        if (w.joinable()) {
            w.join();
        }
    }
    workers_.clear();
    if (db_writer_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(db_write_mutex_);
            db_writer_stop_ = true;
        }
        db_write_cv_.notify_all();
        db_writer_.join();
    }
}

void ThumbnailPipeline::enqueue_db_write(PendingDbWrite&& item) {
    if (!db_.is_open()) return;
    if (!db_writer_.joinable()) {
        // Fallback synchronous commit if process_request is called without start().
        DatabaseManager::WriteTransaction transaction(db_);
        if (transaction) {
            FileStamp tx_stamp;
            if (read_file_stamp(item.filepath, tx_stamp) && tx_stamp == item.stamp) {
                bool ok = true;
                if (!item.jpeg.empty() && !item.tier.empty()) {
                    ok = transaction.store_thumbnail(item.hash, item.tier, item.jpeg);
                }
                if (ok) ok = transaction.store_file_record(item.filepath, item.hash, item.stamp);
                if (ok && !item.sq128_jpeg.empty() && !transaction.has_thumbnail(item.hash, "sq128")) {
                    ok = transaction.store_thumbnail(item.hash, "sq128", item.sq128_jpeg);
                }
                if (ok && item.has_meta) {
                    ImageMetadata existing{};
                    bool exists = transaction.get_image_metadata(item.hash, existing);
                    if (!exists || item.meta.orig_width > existing.orig_width || item.meta.orig_height > existing.orig_height) {
                        ok = transaction.store_image_metadata(item.hash, item.meta);
                    }
                }
                if (ok) transaction.commit();
            }
        }
        return;
    }

    std::unique_lock<std::mutex> lock(db_write_mutex_);
    db_write_cv_.wait(lock, [&] { return pending_writes_.size() < MAX_PENDING_WRITES || stop_requested_.load(); });
    if (stop_requested_.load()) return;
    pending_writes_.push_back(std::move(item));
    lock.unlock();
    db_write_cv_.notify_one();
}

void ThumbnailPipeline::db_writer_thread() {
    constexpr size_t BATCH_MAX = 64;
    std::vector<PendingDbWrite> batch;
    batch.reserve(BATCH_MAX);

    while (true) {
        batch.clear();
        {
            std::unique_lock<std::mutex> lock(db_write_mutex_);
            db_write_cv_.wait(lock, [&] { return !pending_writes_.empty() || db_writer_stop_; });
            if (pending_writes_.empty() && db_writer_stop_) break;

            // Coalesce bursty completions briefly (up to 20ms) when fewer than BATCH_MAX items are waiting.
            if (!db_writer_stop_ && pending_writes_.size() < BATCH_MAX) {
                db_write_cv_.wait_for(lock, std::chrono::milliseconds(20), [&] {
                    return pending_writes_.size() >= BATCH_MAX || db_writer_stop_;
                });
            }
            while (!pending_writes_.empty() && batch.size() < BATCH_MAX) {
                batch.push_back(std::move(pending_writes_.front()));
                pending_writes_.pop_front();
            }
        }
        db_write_cv_.notify_all();
        if (batch.empty()) continue;

        DatabaseManager::WriteTransaction transaction(db_);
        bool committed = false;
        if (transaction) {
            bool ok = true;
            for (const auto& item : batch) {
                FileStamp tx_stamp;
                if (!read_file_stamp(item.filepath, tx_stamp) || tx_stamp != item.stamp) {
                    continue;
                }
                if (!item.jpeg.empty() && !item.tier.empty()) {
                    if (!transaction.store_thumbnail(item.hash, item.tier, item.jpeg)) { ok = false; break; }
                }
                if (!transaction.store_file_record(item.filepath, item.hash, item.stamp)) { ok = false; break; }
                if (!item.sq128_jpeg.empty() && !transaction.has_thumbnail(item.hash, "sq128")) {
                    if (!transaction.store_thumbnail(item.hash, "sq128", item.sq128_jpeg)) { ok = false; break; }
                }
                if (item.has_meta) {
                    ImageMetadata existing{};
                    bool exists = transaction.get_image_metadata(item.hash, existing);
                    if (!exists || item.meta.orig_width > existing.orig_width || item.meta.orig_height > existing.orig_height ||
                        (item.meta.exif_timestamp != 0 && existing.exif_timestamp == 0)) {
                        if (!transaction.store_image_metadata(item.hash, item.meta)) { ok = false; break; }
                    }
                }
            }
            if (ok) committed = transaction.commit();
            else transaction.abort();
        }
        if (!committed) {
            update_queue_.enqueue(UpdateEvent::make_message(UpdateEvent::Type::DATABASE_ERROR,
                "Could not save thumbnails. Check free disk space and cache permissions, then rescan."));
        }
    }
}

void ThumbnailPipeline::set_generation(uint64_t gen) {
    current_generation_ = gen;
    std::lock_guard<std::mutex> lock(wake_mutex_);
    for (auto it = requests_.begin(); it != requests_.end();) {
        if (it->second.generation && it->second.generation < gen) it = requests_.erase(it);
        else ++it;
    }
}

uint64_t ThumbnailPipeline::get_generation() const { return current_generation_; }

bool ThumbnailPipeline::request_thumbnail(size_t id, const std::string& path, const std::string& hash,
        ThumbQuality quality, bool urgent, uint64_t generation, int w, int h, uint64_t revision) {
    // Always normalize non-square quality requests to canonical power-of-2 tiers
    // so LMDB never accumulates arbitrary uncollectable pixel keys.
    if (!is_square_quality(quality)) {
        quality = canonical_thumb_quality(static_cast<int>(quality));
    }

    std::lock_guard<std::mutex> lock(wake_mutex_);
    if (stop_requested_) return false;
    const auto key = std::make_pair(id, urgent);
    if (!requests_.count(key)) {
        if (!urgent && requests_.size() >= 64) return false;
        if (requests_.size() >= MAX_REQUESTS) {
            if (!urgent) return false;
            auto non_urgent = std::find_if(requests_.begin(), requests_.end(),
                                           [](const auto& item) { return !item.first.second; });
            if (non_urgent == requests_.end()) return false;
            requests_.erase(non_urgent);
        }
    }
    requests_[key] = {id, path, quality, hash, generation, w, h, {update_queue_.session(), id, revision, 0}};
    wake_cv_.notify_one();
    return true;
}

void ThumbnailPipeline::worker_thread() {
    while (!stop_requested_) {
        ThumbRequest req;
        bool urgent = false;
        {
            std::unique_lock<std::mutex> lock(wake_mutex_);
            auto pick_ready = [&]() {
                // Prefer urgent items that are not already being decoded by another worker.
                // On rotational HDDs, use elevator-style filepath ordering within the same
                // urgency tier to minimize disk head seeks across directories.
                const bool use_elevator = rotational_mode_.load(std::memory_order_relaxed);
                auto best_urgent = requests_.end();
                auto best_bg = requests_.end();
                auto better = [&](auto cand, auto cur) -> bool {
                    if (cur == requests_.end()) return true;
                    if (!use_elevator) return false;
                    const std::string& cp = cand->second.filepath;
                    const std::string& bp = cur->second.filepath;
                    const bool c_after = (cp >= last_dispatched_path_);
                    const bool b_after = (bp >= last_dispatched_path_);
                    if (c_after != b_after) return c_after;
                    return cp < bp;
                };
                for (auto it = requests_.begin(); it != requests_.end(); ++it) {
                    if (in_flight_.count(it->second.image_index)) continue;
                    if (it->first.second) {
                        if (!use_elevator) return it;
                        if (better(it, best_urgent)) best_urgent = it;
                    } else if (best_urgent == requests_.end()) {
                        if (better(it, best_bg)) best_bg = it;
                    }
                }
                return (best_urgent != requests_.end()) ? best_urgent : best_bg;
            };
            wake_cv_.wait(lock, [&] { return stop_requested_ || pick_ready() != requests_.end(); });
            if (stop_requested_) break;
            auto next = pick_ready();
            if (next == requests_.end()) continue;
            urgent = next->first.second;
            req = std::move(next->second);
            last_dispatched_path_ = req.filepath;
            requests_.erase(next);
            in_flight_.insert(req.image_index);
        }

        struct InFlightGuard {
            ThumbnailPipeline* self;
            size_t id;
            ~InFlightGuard() {
                std::lock_guard<std::mutex> lock(self->wake_mutex_);
                self->in_flight_.erase(id);
                self->wake_cv_.notify_one();
            }
        } guard{this, req.image_index};

        if (req.generation && req.generation < current_generation_) continue;
        WorkPermit work(&stop_requested_, urgent);
        if (!work) break;
        process_request(req, false);
    }
}

bool ThumbnailPipeline::process_request(const ThumbRequest& req, bool is_upgrade) {
    try {
        FileStamp before, after;
        if (!read_file_stamp(req.filepath, before)) return false;
        if (before.device != 0 && platform::is_device_rotational(before.device)) {
            rotational_mode_.store(true, std::memory_order_relaxed);
        }
        std::string hash;
        std::vector<uint8_t> prefetched_bytes;
        bool had_valid_record = db_.is_open() && db_.get_valid_hash_for_path(req.filepath, hash);
        if (!had_valid_record) {
            // Single-read fast path: for regular files <= 32 MB and archive/office members,
            // read/extract once and hash in memory so slow HDDs don't read the file twice!
            if (!read_and_hash_image_bytes(req.filepath, prefetched_bytes, hash, &stop_requested_)) {
                if (!compute_file_hash(req.filepath, hash, &stop_requested_)) return false;
            }
        }
        // A request names a source version. Never decode new bytes under an old hash.
        if ((!req.hash.empty() && req.hash != hash) ||
            !read_file_stamp(req.filepath, after) || before != after) return false;

        const bool want_square = is_square_quality(req.target_quality);
        const int tier_dim = want_square
            ? (req.target_quality == ThumbQuality::SQUARE_64 ? 64 : 128)
            : static_cast<int>(canonical_thumb_quality(static_cast<int>(req.target_quality)));

        if (!is_upgrade && !hash.empty() && db_.is_open()) {
            std::vector<uint8_t> jpeg_data;
            bool target_found = false;
            ThumbQuality found_quality = ThumbQuality::NONE;

            if (want_square) {
                std::string sq_tier = (req.target_quality == ThumbQuality::SQUARE_64) ? "sq64" : "sq128";
                if (db_.get_thumbnail(hash, sq_tier, jpeg_data)) {
                    target_found = true;
                    found_quality = req.target_quality;
                } else if (db_.get_thumbnail(hash, "sq128", jpeg_data)) {
                    target_found = true;
                    found_quality = ThumbQuality::SQUARE_128;
                } else if (db_.get_thumbnail(hash, "sq64", jpeg_data)) {
                    target_found = true;
                    found_quality = ThumbQuality::SQUARE_64;
                }
            } else {
                std::string tier = std::to_string(tier_dim);
                if (db_.get_thumbnail(hash, tier, jpeg_data)) {
                    target_found = true;
                    found_quality = canonical_thumb_quality(tier_dim);
                } else {
                    for (int sz : {2048, 1024, 512, 256, 128, 64, 32}) {
                        if (db_.get_thumbnail(hash, std::to_string(sz), jpeg_data)) {
                            target_found = true;
                            found_quality = static_cast<ThumbQuality>(sz);
                            break;
                        }
                    }
                }
            }

            if (target_found) {
                int cache_w = 0, cache_h = 0, cache_channels = 0;
                if (!stbi_info_from_memory(jpeg_data.data(), static_cast<int>(jpeg_data.size()),
                                           &cache_w, &cache_h, &cache_channels) ||
                    cache_w <= 0 || cache_h <= 0 || uint64_t(cache_w) * cache_h > 16000000) {
                    target_found = false;
                } else {
                    // Reserve accurate decode memory instead of a hardcoded 64 MB slab.
                    const size_t est_bytes = std::max<size_t>(
                        2ULL * 1024 * 1024,
                        static_cast<size_t>(cache_w) * cache_h * 4 + 512 * 1024);
                    auto memory = ByteBudget::decode().acquire(est_bytes, &stop_requested_);
                    if (!memory) return false;

                    std::vector<uint8_t> rgb_decoded;
                    int dec_w = 0, dec_h = 0;
                    if (decode_jpeg(jpeg_data.data(), jpeg_data.size(), rgb_decoded, dec_w, dec_h)) {
                        if (!read_file_stamp(req.filepath, after) || before != after) return false;
                        if (!had_valid_record && db_.is_open() && !hash.empty()) {
                            PendingDbWrite pw;
                            pw.filepath = req.filepath;
                            pw.hash = hash;
                            pw.stamp = before;
                            enqueue_db_write(std::move(pw));
                        }

                        int meta_orig_w = 0, meta_orig_h = 0;
                        {
                            ImageMetadata meta{};
                            if (db_.get_image_metadata(hash, meta) &&
                                meta.orig_width > 0 && meta.orig_height > 0) {
                                meta_orig_w = meta.orig_width;
                                meta_orig_h = meta.orig_height;
                            }
                        }

                        // Check if this cached thumbnail already satisfies the requested quality
                        // (including when the source image itself is smaller than req.target_quality).
                        bool sufficient = false;
                        if (want_square) {
                            sufficient = (static_cast<int>(found_quality) >= static_cast<int>(req.target_quality));
                        } else if (!is_square_quality(found_quality)) {
                            if (static_cast<int>(found_quality) >= tier_dim) {
                                sufficient = true;
                            } else if (meta_orig_w > 0 && meta_orig_h > 0 &&
                                       std::max(dec_w, dec_h) >= std::max(meta_orig_w, meta_orig_h)) {
                                sufficient = true;
                            }
                        }

                        // Scale to requested layout dimensions for display if needed (justified grid),
                        // without polluting the canonical LMDB cache.
                        std::vector<uint8_t> display_rgb;
                        int disp_w = dec_w, disp_h = dec_h;
                        if (!want_square && req.layout_w > 0 && req.layout_h > 0 &&
                            (req.layout_w != dec_w || req.layout_h != dec_h)) {
                            disp_w = std::clamp(req.layout_w, 1, 4096);
                            disp_h = std::clamp(req.layout_h, 1, 4096);
                            display_rgb.resize(static_cast<size_t>(disp_w) * disp_h * 3);
                            stbir_resize_uint8_linear(rgb_decoded.data(), dec_w, dec_h, 0,
                                                      display_rgb.data(), disp_w, disp_h, 0, STBIR_RGB);
                        } else {
                            display_rgb = std::move(rgb_decoded);
                        }

                        update_queue_.enqueue(UpdateEvent::make_thumb_rgb_ready(
                            req.image_index, req.filepath, hash, found_quality,
                            std::move(display_rgb), disp_w, disp_h, req.generation,
                            meta_orig_w, meta_orig_h
                        ), req.token);

                        if (sufficient) return true;
                        if (req.generation && req.generation < current_generation_) return true;
                        memory.reset();
                        return process_request(req, true);
                    }
                }
            }
        }

        // Decode from source file at the canonical tier dimension (never upscaling).
        const int decode_dim = std::max(tier_dim, want_square ? tier_dim : std::max(req.layout_w, req.layout_h));
        const int clamped_dim = std::clamp(decode_dim, 32, 2048);
        DecodeResult decoded;
        // On rotational HDDs, if we already had a cached hash (or upgrade pass) and haven't
        // prefetched bytes yet, read regular files <= 32 MB sequentially under the per-device
        // I/O guard first so CPU decoding stays parallel without competing disk head seeks.
        if (prefetched_bytes.empty() && before.device != 0 &&
            platform::is_device_rotational(before.device) &&
            !parse_virtual_image_path(req.filepath).is_virtual) {
            std::string dummy_hash;
            (void)read_and_hash_image_bytes(req.filepath, prefetched_bytes, dummy_hash, &stop_requested_);
        }
        if (!prefetched_bytes.empty()) {
            decoded = decode_image_memory(prefetched_bytes.data(), prefetched_bytes.size(), "",
                                          clamped_dim, clamped_dim, &stop_requested_);
            prefetched_bytes.clear();
            prefetched_bytes.shrink_to_fit();
        } else {
            decoded = decode_image(req.filepath, clamped_dim, clamped_dim, &stop_requested_);
        }
        if (!decoded) {
            if (decoded.status != DecodeStatus::CANCELLED) {
                auto event = UpdateEvent::make_thumb_failed(req.image_index, req.filepath, req.target_quality);
                event.message = decoded.error;
                update_queue_.enqueue(std::move(event), req.token);
            }
            return false;
        }

        const int w = decoded.width;
        const int h = decoded.height;
        const int orig_w = decoded.source.width;
        const int orig_h = decoded.source.height;
        const uint8_t* source_data = decoded.rgb.data();

        std::vector<uint8_t> cache_rgb;
        int cache_w = 0, cache_h = 0;
        std::vector<uint8_t> display_rgb;
        int disp_w = 0, disp_h = 0;
        std::vector<uint8_t> sq128_jpeg;

        if (want_square) {
            cache_w = tier_dim;
            cache_h = tier_dim;
            int sq_dim = std::min(w, h);
            int crop_x = (w - sq_dim) / 2;
            int crop_y = (h - sq_dim) / 2;
            const uint8_t* crop_src = source_data + (static_cast<size_t>(crop_y) * w + crop_x) * 3;
            cache_rgb.resize(static_cast<size_t>(cache_w) * cache_h * 3);
            stbir_resize_uint8_linear(crop_src, sq_dim, sq_dim, w * 3,
                                      cache_rgb.data(), cache_w, cache_h, 0, STBIR_RGB);
            disp_w = cache_w;
            disp_h = cache_h;
        } else {
            // Canonical aspect-preserving tier dimensions (never upscale past decoded dimensions).
            const double tier_scale = std::min({1.0, static_cast<double>(tier_dim) / w, static_cast<double>(tier_dim) / h});
            cache_w = std::max(1, static_cast<int>(std::round(w * tier_scale)));
            cache_h = std::max(1, static_cast<int>(std::round(h * tier_scale)));
            if (cache_w == w && cache_h == h) {
                cache_rgb = std::move(decoded.rgb);
                source_data = cache_rgb.data();
            } else {
                cache_rgb.resize(static_cast<size_t>(cache_w) * cache_h * 3);
                stbir_resize_uint8_linear(source_data, w, h, 0,
                                          cache_rgb.data(), cache_w, cache_h, 0, STBIR_RGB);
            }

            // Produce display RGB at requested layout box dimensions (or canonical tier if unspecified).
            if (req.layout_w > 0 && req.layout_h > 0) {
                disp_w = std::clamp(req.layout_w, 1, 4096);
                disp_h = std::clamp(req.layout_h, 1, 4096);
            } else {
                disp_w = cache_w;
                disp_h = cache_h;
            }
            if (disp_w != cache_w || disp_h != cache_h) {
                display_rgb.resize(static_cast<size_t>(disp_w) * disp_h * 3);
                stbir_resize_uint8_linear(cache_rgb.data(), cache_w, cache_h, 0,
                                          display_rgb.data(), disp_w, disp_h, 0, STBIR_RGB);
            }

            // Generate sq128 companion thumbnail for instant treemap switching
            if (cache_w > 0 && cache_h > 0) {
                int sq_dim = std::min(cache_w, cache_h);
                int crop_x = (cache_w - sq_dim) / 2;
                int crop_y = (cache_h - sq_dim) / 2;
                const uint8_t* crop_src = cache_rgb.data() + (static_cast<size_t>(crop_y) * cache_w + crop_x) * 3;
                std::vector<uint8_t> sq128_rgb(128 * 128 * 3);
                stbir_resize_uint8_linear(crop_src, sq_dim, sq_dim, cache_w * 3,
                                          sq128_rgb.data(), 128, 128, 0, STBIR_RGB);
                sq128_jpeg = encode_jpeg(sq128_rgb.data(), 128, 128, 85);
            }
        }

        if (!read_file_stamp(req.filepath, after) || before != after || stop_requested_) return false;
        std::vector<uint8_t> jpeg_data_out = encode_jpeg(cache_rgb.data(), cache_w, cache_h, 85);

        if (display_rgb.empty()) display_rgb = std::move(cache_rgb);
        update_queue_.enqueue(UpdateEvent::make_thumb_rgb_ready(
            req.image_index, req.filepath, hash, req.target_quality,
            std::move(display_rgb), disp_w, disp_h, req.generation,
            (orig_w > 0) ? orig_w : w, (orig_h > 0) ? orig_h : h,
            decoded.source.exif_timestamp
        ), req.token);

        if (db_.is_open() && !hash.empty() && !jpeg_data_out.empty()) {
            PendingDbWrite pw;
            pw.filepath = req.filepath;
            pw.hash = hash;
            pw.stamp = before;
            pw.tier = want_square
                ? (req.target_quality == ThumbQuality::SQUARE_64 ? "sq64" : "sq128")
                : std::to_string(tier_dim);
            pw.jpeg = std::move(jpeg_data_out);
            pw.sq128_jpeg = std::move(sq128_jpeg);
            pw.meta.file_size = decoded.source.encoded_size > 0 ? decoded.source.encoded_size : before.size;
            pw.meta.file_timestamp = static_cast<uint64_t>(before.modified_ns / 1000000000);
            pw.meta.orig_width = (orig_w > 0) ? orig_w : w;
            pw.meta.orig_height = (orig_h > 0) ? orig_h : h;
            pw.meta.exif_timestamp = decoded.source.exif_timestamp;
            pw.has_meta = true;
            enqueue_db_write(std::move(pw));
        }
        return true;
    } catch (const std::exception& e) {
        auto event = UpdateEvent::make_thumb_failed(req.image_index, req.filepath, req.target_quality);
        event.message = e.what();
        update_queue_.enqueue(std::move(event), req.token);
        return false;
    }
}

bool ThumbnailPipeline::decode_jpeg(const uint8_t* jpeg_data, size_t jpeg_size, std::vector<uint8_t>& rgb_data, int& width, int& height) {
    return decode_jpeg_memory(jpeg_data, jpeg_size, rgb_data, width, height, true);
}
