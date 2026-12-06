#include "thumbnail_scheduler.h"
#include <algorithm>
#include <cmath>
#include <unordered_set>

namespace {

ThumbQuality needed_quality_for_dim(double max_dim) {
    if (max_dim <= 64.0)   return ThumbQuality::SMALL;
    if (max_dim <= 128.0)  return ThumbQuality::MEDIUM;
    if (max_dim <= 256.0)  return ThumbQuality::LARGE;
    if (max_dim <= 512.0)  return ThumbQuality::XLARGE;
    if (max_dim <= 1024.0) return ThumbQuality::XXLARGE;
    return ThumbQuality::FULL;
}

int current_entry_max_res(const ImageEntry& entry) {
    int res = 0;
    if (!entry.square_thumb.rgb_data.empty()) {
        res = std::max(res, std::max(entry.square_thumb.width, entry.square_thumb.height));
    }
    if (entry.best_quality != ThumbQuality::NONE && !entry.scaled.rgb_data.empty()) {
        res = std::max(res, std::max(entry.scaled.width, entry.scaled.height));
    }
    if (entry.best_quality != ThumbQuality::NONE && !entry.decoded.rgb_data.empty()) {
        res = std::max(res, std::max(entry.decoded.width, entry.decoded.height));
    }
    return res;
}

} // namespace

void ThumbnailScheduler::invalidate_view(ThumbnailPipeline* pipeline) {
    ++generation_;
    if (pipeline) pipeline->set_generation(generation_);
    last_visible_.clear();
    has_last_state_ = false;
}

void ThumbnailScheduler::reset() {
    ++generation_;
    last_visible_.clear();
    has_last_state_ = false;
    background_to_queue_.clear();
}

void ThumbnailScheduler::enqueue_background(size_t image_id) {
    background_to_queue_.insert(image_id);
}

void ThumbnailScheduler::on_thumbnail_fulfilled(size_t image_id) {
    background_to_queue_.erase(image_id);
}

void ThumbnailScheduler::remove(size_t image_id) {
    background_to_queue_.erase(image_id);
}

void ThumbnailScheduler::admit_background(const ImageStore& store, ThumbnailPipeline* pipeline,
                                          bool scan_complete, int max_admit) {
    if (!pipeline || !scan_complete) return;
    for (int admitted = 0; admitted < max_admit && !background_to_queue_.empty(); ++admitted) {
        auto it = background_to_queue_.begin();
        const size_t id = *it;
        if (!store.contains(id)) {
            background_to_queue_.erase(it);
            continue;
        }
        const auto& entry = store.get(id);
        // Skip if foreground work already produced at least a LARGE thumbnail.
        if (entry.best_quality >= ThumbQuality::LARGE && !entry.scaled.rgb_data.empty()) {
            background_to_queue_.erase(it);
            continue;
        }
        if (!pipeline->request_thumbnail(id, entry.filepath, entry.content_hash, ThumbQuality::LARGE,
                                         false, 0, 0, 0, entry.revision)) {
            break;
        }
        background_to_queue_.erase(it);
    }
}

bool ThumbnailScheduler::queue_thumbnail(ImageStore& store, ThumbnailPipeline* pipeline,
                                         size_t id, const std::string& path, const std::string& hash,
                                         ThumbQuality quality, bool urgent, uint64_t generation,
                                         int w, int h, uint64_t revision) {
    if (pipeline && pipeline->request_thumbnail(id, path, hash, quality, urgent, generation, w, h, revision)) {
        return true;
    }
    if (store.contains(id)) {
        store.get(id).last_requested_generation = 0;
    }
    return false;
}

bool ThumbnailScheduler::reprioritize(ImageStore& store,
                                      ThumbnailPipeline* pipeline,
                                      const ViewState& state,
                                      const LayoutEngine::LayoutResult& layout,
                                      const std::vector<size_t>& visible_indices,
                                      const std::vector<LayoutEngine::LayoutResult::Box>& visible_boxes,
                                      const std::vector<LayoutEngine::LayoutResult::Box>& prefetch_boxes) {
    store.mark_visible(visible_indices);
    if (!pipeline) return false;

    if (state.layout == LayoutEngine::LayoutType::TREEMAP ||
        state.layout == LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP) {
        return schedule_treemap(store, pipeline, state, layout, visible_indices);
    }
    return schedule_justified(store, pipeline, state, visible_indices, visible_boxes, prefetch_boxes);
}

bool ThumbnailScheduler::schedule_treemap(ImageStore& store, ThumbnailPipeline* pipeline,
                                          const ViewState& state,
                                          const LayoutEngine::LayoutResult& layout,
                                          const std::vector<size_t>& visible_indices) {
    const bool all_thumbs = (state.treemap_style == VirtualViewport::TreemapRenderStyle::ALL_THUMBNAILS);
    const double min_size = (state.hierarchy_thumbnail_threshold <= 1.0)
        ? 1.0
        : (all_thumbs ? state.hierarchy_thumbnail_threshold : (state.hierarchy_thumbnail_threshold * 2.0));

    // Only bump generation when the view geometry, layout, filter, metric, style, or visible set actually changes.
    // Never bump generation solely because a prior refill hit the pipeline queue cap — doing so would cancel
    // all in-flight jobs and livelock treemaps with >512 visible items!
    const bool geometry_changed =
        !has_last_state_ ||
        state.viewport_w != last_state_.viewport_w ||
        state.viewport_h != last_state_.viewport_h ||
        state.layout != last_state_.layout ||
        state.directory_filter != last_state_.directory_filter ||
        state.treemap_metric != last_state_.treemap_metric ||
        state.treemap_style != last_state_.treemap_style ||
        state.hierarchy_thumbnail_threshold != last_state_.hierarchy_thumbnail_threshold ||
        (state.scan_complete && !last_state_.scan_complete);

    const bool visible_changed =
        visible_indices.size() != last_visible_.size() ||
        visible_indices != last_visible_;

    // While scanning is still discovering new files every 200ms, avoid bumping generation
    // on pure visible-set growth so in-flight thumbnails complete cleanly instead of thrashing.
    if (geometry_changed || (state.scan_complete && visible_changed)) {
        ++generation_;
        pipeline->set_generation(generation_);
        last_state_ = state;
        last_visible_ = visible_indices;
        has_last_state_ = true;
    } else if (visible_changed) {
        last_state_ = state;
        last_visible_ = visible_indices;
        has_last_state_ = true;
    }

    struct ReqItem {
        size_t idx;
        double w;
        double h;
        double area;
    };
    std::vector<ReqItem> req_items;
    req_items.reserve(layout.boxes.size());

    for (const auto& box : layout.boxes) {
        if (box.w >= min_size && box.h >= min_size && store.contains(box.image_index)) {
            req_items.push_back({box.image_index, box.w, box.h, box.w * box.h});
        }
    }

    std::sort(req_items.begin(), req_items.end(), [](const ReqItem& a, const ReqItem& b) {
        return a.area > b.area;
    });

    const size_t max_treemap_requests = (state.hierarchy_thumbnail_threshold <= 1.0) ? 100000 : 4000;
    size_t count = 0;
    bool deferred = false;

    for (const auto& item : req_items) {
        if (++count > max_treemap_requests) break;
        auto& entry = store.get(item.idx);
        if (entry.best_quality == ThumbQuality::FAILED) continue;
        if (entry.last_requested_generation >= generation_) continue;

        const double max_dim = std::max(item.w, item.h);
        const ThumbQuality needed = needed_quality_for_dim(max_dim);
        const int cur_res = current_entry_max_res(entry);
        const int native_max = std::max(entry.original_width, entry.original_height);
        const int effective_needed = (native_max > 0) ? std::min(static_cast<int>(needed), native_max) : static_cast<int>(needed);
        const bool needs_upgrade = (cur_res < effective_needed);
        const bool missing = (cur_res == 0);

        if (all_thumbs && max_dim <= 128.0) {
            if (missing) {
                entry.last_requested_generation = generation_;
                const ThumbQuality sq_q = (max_dim <= 64.0) ? ThumbQuality::SQUARE_64 : ThumbQuality::SQUARE_128;
                if (!queue_thumbnail(store, pipeline, item.idx, entry.filepath, entry.content_hash,
                                     sq_q, true, generation_,
                                     static_cast<int>(item.w), static_cast<int>(item.h), entry.revision)) {
                    deferred = true;
                    break; // Queue is full; stop hammering and refill on next tick at same generation.
                }
            }
        } else if (needs_upgrade || missing) {
            entry.last_requested_generation = generation_;
            const ThumbQuality req_quality = std::max(needed, entry.best_quality);
            if (!queue_thumbnail(store, pipeline, item.idx, entry.filepath, entry.content_hash,
                                 req_quality, true, generation_,
                                 static_cast<int>(item.w), static_cast<int>(item.h), entry.revision)) {
                deferred = true;
                break;
            }
        }
    }

    return deferred;
}

bool ThumbnailScheduler::schedule_justified(ImageStore& store, ThumbnailPipeline* pipeline,
                                            const ViewState& state,
                                            const std::vector<size_t>& visible_indices,
                                            const std::vector<LayoutEngine::LayoutResult::Box>& visible_boxes,
                                            const std::vector<LayoutEngine::LayoutResult::Box>& prefetch_boxes) {
    const bool view_changed =
        !has_last_state_ ||
        state.viewport_w != last_state_.viewport_w ||
        state.layout != last_state_.layout ||
        state.directory_filter != last_state_.directory_filter ||
        state.target_height != last_state_.target_height ||
        visible_indices != last_visible_;

    if (view_changed) {
        ++generation_;
        pipeline->set_generation(generation_);
        last_state_ = state;
        last_visible_ = visible_indices;
        has_last_state_ = true;
    }

    bool deferred = false;
    for (const auto& box : visible_boxes) {
        const size_t idx = box.image_index;
        if (!store.contains(idx)) continue;
        auto& entry = store.get(idx);
        if (entry.best_quality == ThumbQuality::FAILED) continue;
        if (entry.last_requested_generation >= generation_) continue;

        const double layout_w = box.w;
        const double layout_h = box.h;
        const ThumbQuality needed = needed_quality_for_dim(std::max(layout_w, layout_h));

        const bool size_mismatch = (entry.scaled.layout_width  != static_cast<int>(layout_w) ||
                                    entry.scaled.layout_height != static_cast<int>(layout_h));
        const bool needs_upgrade = (entry.scaled.quality < needed);
        const bool missing_or_mismatch = (entry.best_quality == ThumbQuality::NONE ||
                                          entry.scaled.rgb_data.empty() ||
                                          size_mismatch || needs_upgrade);

        if (missing_or_mismatch) {
            entry.last_requested_generation = generation_;
            const ThumbQuality req_quality = std::max(needed, entry.best_quality);
            if (!queue_thumbnail(store, pipeline, idx, entry.filepath, entry.content_hash,
                                 req_quality, true, generation_,
                                 static_cast<int>(layout_w), static_cast<int>(layout_h), entry.revision)) {
                deferred = true;
                break;
            }
        }
    }

    // Only prefetch off-screen neighbors when urgent visible items didn't already saturate the queue.
    if (!deferred) {
        std::unordered_set<size_t> visible_set(visible_indices.begin(), visible_indices.end());
        for (const auto& box : prefetch_boxes) {
            const size_t idx = box.image_index;
            if (visible_set.count(idx) || !store.contains(idx)) continue;

            auto& entry = store.get(idx);
            if (entry.best_quality == ThumbQuality::FAILED) continue;
            if (entry.last_requested_generation >= generation_) continue;

            const double layout_w = box.w;
            const double layout_h = box.h;
            const bool size_mismatch = (entry.scaled.layout_width  != static_cast<int>(layout_w) ||
                                        entry.scaled.layout_height != static_cast<int>(layout_h));
            const bool missing_or_mismatch = (entry.best_quality == ThumbQuality::NONE ||
                                              entry.scaled.rgb_data.empty() ||
                                              size_mismatch);
            if (missing_or_mismatch) {
                entry.last_requested_generation = generation_;
                if (!queue_thumbnail(store, pipeline, idx, entry.filepath, entry.content_hash,
                                     ThumbQuality::LARGE, false, generation_,
                                     static_cast<int>(layout_w), static_cast<int>(layout_h), entry.revision)) {
                    break;
                }
            }
        }
    }

    return deferred;
}
