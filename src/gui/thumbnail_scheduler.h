#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>
#include "image_store.h"
#include "layout_engine.h"
#include "thumbnail_pipeline.h"
#include "virtual_viewport.h"

// Coordinates foreground thumbnail prioritization, generation invalidation,
// queue-capacity refilling (without livelocking generation numbers), and
// background database-build admission control.
class ThumbnailScheduler {
public:
    struct ViewState {
        LayoutEngine::LayoutType layout = LayoutEngine::LayoutType::HIERARCHICAL_TREEMAP;
        LayoutEngine::TreemapMetric treemap_metric = LayoutEngine::TreemapMetric::FILE_SIZE;
        VirtualViewport::TreemapRenderStyle treemap_style = VirtualViewport::TreemapRenderStyle::ALL_THUMBNAILS;
        std::string directory_filter;
        double target_height = 0.0;
        double hierarchy_thumbnail_threshold = 8.0;
        int viewport_w = 0;
        int viewport_h = 0;
        bool scan_complete = true;
    };

    uint64_t generation() const { return generation_; }

    // Bumps generation and notifies pipeline; call when layout/filter/sort/mode changes.
    void invalidate_view(ThumbnailPipeline* pipeline);

    // Resets all tracked state (e.g., on directory switch or full rescan).
    void reset();

    // Background admission tracking for newly discovered uncached entries.
    void enqueue_background(size_t image_id);
    void on_thumbnail_fulfilled(size_t image_id);
    void remove(size_t image_id);
    size_t background_pending_count() const { return background_to_queue_.size(); }

    // Admits up to max_admit background jobs into the pipeline when scan is complete.
    void admit_background(const ImageStore& store, ThumbnailPipeline* pipeline,
                          bool scan_complete, int max_admit = 16);

    // Schedules visible (and optional prefetch) thumbnail requests.
    // Returns true if any urgent request was deferred due to a full pipeline queue
    // (caller should retry after a short delay without invalidating generation).
    bool reprioritize(ImageStore& store,
                      ThumbnailPipeline* pipeline,
                      const ViewState& state,
                      const LayoutEngine::LayoutResult& layout,
                      const std::vector<size_t>& visible_indices,
                      const std::vector<LayoutEngine::LayoutResult::Box>& visible_boxes,
                      const std::vector<LayoutEngine::LayoutResult::Box>& prefetch_boxes);

    // Direct helper for one-off urgent requests (e.g., single-image overview).
    bool queue_thumbnail(ImageStore& store, ThumbnailPipeline* pipeline,
                         size_t id, const std::string& path, const std::string& hash,
                         ThumbQuality quality, bool urgent, uint64_t generation,
                         int w, int h, uint64_t revision);

private:
    bool schedule_treemap(ImageStore& store, ThumbnailPipeline* pipeline,
                          const ViewState& state,
                          const LayoutEngine::LayoutResult& layout,
                          const std::vector<size_t>& visible_indices);

    bool schedule_justified(ImageStore& store, ThumbnailPipeline* pipeline,
                            const ViewState& state,
                            const std::vector<size_t>& visible_indices,
                            const std::vector<LayoutEngine::LayoutResult::Box>& visible_boxes,
                            const std::vector<LayoutEngine::LayoutResult::Box>& prefetch_boxes);

    uint64_t generation_ = 0;
    ViewState last_state_;
    std::vector<size_t> last_visible_;
    bool has_last_state_ = false;
    std::unordered_set<size_t> background_to_queue_;
};
