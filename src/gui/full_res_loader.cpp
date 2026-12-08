#include "full_res_loader.h"
#include "utils.h"

FullResLoader::FullResLoader(moodycamel::ConcurrentQueue<UpdateEvent>& update_queue, uint64_t session)
    : update_queue_(update_queue, session, &stop_requested_) {
    worker_ = std::thread(&FullResLoader::worker_thread, this);
}

FullResLoader::~FullResLoader() {
    stop_requested_ = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_cancel_) active_cancel_->store(true);
        cv_.notify_one();
    }
    if (worker_.joinable()) {
        worker_.join();
    }
}

void FullResLoader::request(size_t image_index, const std::string& filepath, uint64_t revision, uint64_t request) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++cancellation_;
    if (active_cancel_) active_cancel_->store(true);
    pending_token_ = {update_queue_.session(), image_index, revision, request};
    pending_index_ = image_index;
    pending_filepath_ = filepath;
    has_request_ = true;
    cv_.notify_one();
}

void FullResLoader::cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    ++cancellation_;
    if (active_cancel_) active_cancel_->store(true);
    has_request_ = false;
}

void FullResLoader::worker_thread() {
    while (!stop_requested_) {
        size_t image_index;
        std::string filepath;
        JobToken token;
        uint64_t cancellation;
        std::shared_ptr<std::atomic<bool>> req_cancel;

        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return stop_requested_ || has_request_; });

            if (stop_requested_) break;

            token = pending_token_;
            cancellation = cancellation_;
            image_index = pending_index_;
            filepath = pending_filepath_;
            has_request_ = false;
            req_cancel = std::make_shared<std::atomic<bool>>(false);
            active_cancel_ = req_cancel;
        }

        WorkPermit work(req_cancel.get(), true);
        if (!work) continue;

        AnimatedImageData anim;
        if (decode_animation_frames(filepath, anim, 256, 96ULL * 1024 * 1024, req_cancel.get()) && anim) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stop_requested_ || cancellation != cancellation_ || req_cancel->load()) continue;
            }
            std::vector<uint8_t> first_frame = anim.frames_rgb[0];
            auto ev = UpdateEvent::make_full_res_ready(image_index, filepath,
                std::move(first_frame), anim.width, anim.height);
            ev.full_res.anim_frames = std::move(anim.frames_rgb);
            ev.full_res.anim_delays_ms = std::move(anim.delays_ms);
            update_queue_.enqueue(std::move(ev), token);
            continue;
        }

        auto decoded = decode_image(filepath, 0, 0, req_cancel.get());
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stop_requested_ || cancellation != cancellation_ || req_cancel->load()) continue;
        }
        if (decoded) {
            update_queue_.enqueue(UpdateEvent::make_full_res_ready(image_index, filepath,
                std::move(decoded.rgb), decoded.width, decoded.height), token);
        } else {
            auto event = UpdateEvent::make_message(decoded.status == DecodeStatus::CANCELLED ?
                UpdateEvent::Type::JOB_CANCELLED : UpdateEvent::Type::FULL_RES_FAILED, decoded.error);
            event.full_res.image_index = image_index;
            event.full_res.filepath = filepath;
            update_queue_.enqueue(std::move(event), token);
        }
    }
}
