#pragma once

#include "utils.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct DjvuPageDescriptor {
    int page = 1; // 1-based page number
    int width = 0;
    int height = 0;
    uint64_t encoded_size = 0;
};

class DjvuImageProvider {
public:
    DjvuImageProvider();
    ~DjvuImageProvider();

    bool list_pages(const std::string& djvu_path,
                    std::vector<DjvuPageDescriptor>& out,
                    const std::atomic<bool>* cancelled = nullptr,
                    std::vector<std::string>* indirect_siblings_out = nullptr);

    bool probe_page(const std::string& djvu_path, int page_1based,
                    DjvuPageDescriptor& out);

    bool compute_page_hash(const std::string& djvu_path, int page_1based,
                           std::string& hash_out,
                           const std::atomic<bool>* cancelled = nullptr);

    bool decode_page(const std::string& djvu_path, int page_1based,
                     int max_w, int max_h,
                     std::vector<uint8_t>& rgb_out, int& out_w, int& out_h,
                     const std::atomic<bool>* cancelled = nullptr);

    bool stream_page_rows(const std::string& djvu_path, int page_1based,
                          int& out_w, int& out_h,
                          const std::function<bool(int y, const uint8_t* rgb_row)>& on_row,
                          const std::atomic<bool>* cancelled = nullptr);

    void clear_cache();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

DjvuImageProvider& default_djvu_image_provider();
