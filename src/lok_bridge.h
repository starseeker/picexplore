#pragma once

#include <atomic>
#include <string>

// Isolated persistent LibreOfficeKit converter bridge.
//
// Converts legacy non-ZIP Office/LibreOffice documents (.doc, .ppt, .xls, .rtf,
// .wpd, .pub, .vsd, .pages, .key, .numbers, .cdr, .sxw, .sxi, .sxc, .sxd, .abw)
// into cached ODF ZIP containers (.odt/.odp/.ods/.odg) using an isolated
// picexplore-lok-helper child process (with automatic idle shutdown and crash
// recovery). Once converted, PicExplore's built-in MIT ZIP reader handles all
// image enumeration, extraction, deduplication, and tiling directly.
class LokDocumentBridge {
public:
    static LokDocumentBridge& instance();

    // Returns true if the isolated helper binary and a system LibreOffice install
    // are available on this machine.
    bool is_available();

    // Convert (or return cached converted ODF path for) a legacy document file.
    // Thread-safe: concurrent calls for different documents serialize cleanly on
    // the persistent helper; concurrent calls for the same document coalesce.
    // Returns true and sets out_odf_path on success.
    bool ensure_converted_odf(const std::string& doc_path,
                              std::string& out_odf_path,
                              const std::atomic<bool>* cancelled = nullptr,
                              std::string* error_out = nullptr);

    // Explicitly shut down any running helper process (also called on exit).
    void shutdown();

private:
    LokDocumentBridge();
    ~LokDocumentBridge();
    LokDocumentBridge(const LokDocumentBridge&) = delete;
    LokDocumentBridge& operator=(const LokDocumentBridge&) = delete;

    struct Impl;
    Impl* impl_ = nullptr;
};
