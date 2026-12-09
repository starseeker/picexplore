#pragma once

#include <FL/Fl_Group.H>
#include <FL/Fl_Tile.H>
#include <FL/Fl_Text_Display.H>
#include <FL/Fl_Text_Buffer.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#ifdef None
#undef None
#endif
#include <string>
#include <functional>
#include <vector>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include "image_store.h"

class InfoPanel : public Fl_Group {
public:
    InfoPanel(int X, int Y, int W, int H, const char* L = 0);
    virtual ~InfoPanel();

    void display_info(const ImageEntry& entry, const std::vector<std::string>& duplicates = {});
    void poll_exif_result();
    void clear_info();
    void set_font_size(int size);
    int  get_font_size() const { return font_size_; }

    // Safe, testable EXIF/PNG/formatting helpers (no UI dependency).
    static std::vector<uint8_t> extract_png_exif_from_file(const std::string& filepath);
    static std::string format_exif_summary(const std::string& filepath);
    static std::string format_exposure_time(double seconds);
    static std::string pop_utf8_codepoint(const std::string& s);

    // Set the root directory (launch-time path). Segments above this are never shown.
    void set_root_dir(const std::string& root);
    void set_database_path(const std::string& db_path);

    // Called when a breadcrumb directory segment is clicked.
    // Receives the absolute path of the selected directory.
    // Only wired when the info panel is already visible.
    std::function<void(const std::string&)> on_dir_clicked;

    // Called when the filename segment in the breadcrumb is clicked.
    std::function<void(const std::string&)> on_file_clicked;

    // Called when the scroll-to-image button is clicked in grid mode.
    std::function<void(const std::string&)> on_scroll_to_image;

    // Called when a duplicate entry in the duplicate list is clicked.
    std::function<void(const std::string&)> on_duplicate_clicked;

    // Called when a duplicate entry in the duplicate list is double-clicked.
    std::function<void(const std::string&)> on_duplicate_double_clicked;

    // Called when the exit-image-view button is clicked in single image mode.
    std::function<void()> on_exit_image_view;

    void set_single_image_mode(bool single_image);

    virtual void resize(int X, int Y, int W, int H) override;
    virtual void show() override;
    virtual void hide() override;

private:
    // crumb_h_ is computed dynamically by rebuild_breadcrumb() based on how
    // many rows the breadcrumb needs at the current font size and panel width.
    int              crumb_h_ = 0;

    Fl_Group*        breadcrumb_bar_;
    Fl_Tile*         tile_group_ = nullptr;
    Fl_Text_Display* text_display_;
    Fl_Text_Buffer*  text_buffer_;
    class DupTileGroup* dup_group_ = nullptr;
    Fl_Box*          dup_header_ = nullptr;
    Fl_Hold_Browser* dup_browser_ = nullptr;
    std::vector<std::string> current_duplicates_;
    int              user_dup_height_ = 0;
    bool             updating_layout_ = false;

    int              font_size_ = 12;
    std::string      root_dir_;
    std::string      db_path_;
    std::string      current_filepath_; // path of last selected image
    std::string      base_info_prefix_; // text before Duplicates line
    std::string      last_exif_filepath_;
    std::string      last_exif_text_;
    bool             is_single_image_mode_ = false;

    // Background EXIF + DB duplicate validation worker (keeps disk I/O off the FLTK UI thread)
    std::thread             exif_worker_;
    std::mutex              exif_mutex_;
    std::condition_variable exif_cv_;
    bool                    exif_stop_ = false;
    uint64_t                exif_seq_ = 0;
    uint64_t                exif_req_seq_ = 0;
    std::string             exif_req_path_;
    std::string             exif_req_hash_;
    std::string             exif_req_db_path_;
    std::vector<std::string> exif_req_candidates_;
    bool                    exif_has_req_ = false;
    uint64_t                exif_ready_seq_ = 0;
    std::string             exif_ready_path_;
    std::string             exif_ready_text_;
    std::vector<std::string> exif_ready_duplicates_;
    bool                    exif_ready_has_duplicates_ = false;
    bool                    exif_has_ready_ = false;
    void                    exif_worker_loop();
    void                    apply_duplicates_ui(const std::vector<std::string>& duplicates);
    std::string             build_full_text(const std::vector<std::string>& duplicates, const std::string& exif_text) const;

    Fl_Button*       action_btn_;
    static const int ACTION_BTN_H = 30;

    struct CrumbData {
        std::string path;
        InfoPanel* panel;
        bool is_file = false;
    };

    void clear_breadcrumb();  // frees user_data strings then clears the group
    void rebuild_breadcrumb();
    void update_action_button();
};
