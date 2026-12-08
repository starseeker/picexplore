#include <iostream>
#include <string>
#include <filesystem>
#include <xxhash.h>
#include <FL/Fl.H>

#include "cxxopts.hpp"
#include "view_config.h"
#include "gui/main_window.h"
#include "gui/app_settings.h"
#include "gui/tile_manager.h"
#include "database.h"
#include "cli/cli_scan.h"
#include "cli/pdf.h"
#include <iomanip>
#include <sstream>

namespace fs = std::filesystem;

int main(int argc, char* argv[]) {
    Fl::lock();
    try {
        cxxopts::Options options("picexplore", "PicExplore - Image Explorer, Batch Scanner & PDF Generator");

        options.add_options()
            ("h,help", "Print usage and options")
            ("d,directory", "Directory of images to view or scan", cxxopts::value<std::string>())
            ("g,glob", "Glob pattern(s) of image files to view or scan", cxxopts::value<std::vector<std::string>>())
            ("n,no-recurse", "Do not recurse into subdirectories when reading a directory")
            ("no-pdfs", "Do not extract or display images embedded inside PDF documents")
            ("no-office", "Do not extract or display images embedded inside Office/EPUB documents (.docx/.odt/.pptx/.xlsx/.epub)")
            ("no-archives", "Do not extract or display images inside archive files (.zip/.tar.gz/.7z/.cbz)")
            ("no-containers", "Disable scanning inside all container files (PDFs, Office documents, and archives)")
            ("inputs", "Directories, image files, documents, archives, or glob patterns to explore", cxxopts::value<std::vector<std::string>>())
            ("s,scan", "Run batch scanner without launching GUI")
            ("pdf", "Generate PDF gallery from database without launching GUI", cxxopts::value<std::string>())
            ("db,database", "Path to LMDB database file", cxxopts::value<std::string>())
            ("l,layout", "PDF Layout: justified, treemap, hierarchical-treemap", cxxopts::value<std::string>()->default_value("justified"))
            ("m,metric", "Treemap Metric: file-size, pixel-area, duplicate-count, equal-size", cxxopts::value<std::string>()->default_value("file-size"))
            ("style", "Treemap Render Style: thumbnails, cushion, file-type-colors", cxxopts::value<std::string>()->default_value("thumbnails"))
            ("paper-size", "Paper Size: letter, legal, tabloid, a4, a3, a2, a1", cxxopts::value<std::string>()->default_value("letter"))
            ("orientation", "Page Orientation: portrait, landscape", cxxopts::value<std::string>()->default_value("portrait"))
            ("page-margin", "Page margin in inches", cxxopts::value<double>()->default_value("0.5"))
            ("dpi", "Print resolution DPI", cxxopts::value<double>()->default_value("300"))
            ("compression", "PDF image compression: jpeg (DCTDecode, default), flate (lossless)", cxxopts::value<std::string>()->default_value("jpeg"))
            ("deduplicate", "Deduplicate identical images in flat PDF layouts")
            ("no-container-labels", "Disable directory container banners and borders in hierarchical treemap")
            ("root-dir", "Root directory for hierarchical treemap", cxxopts::value<std::string>())
            ("row-height", "Target row height in pixels for justified PDF layout", cxxopts::value<int>()->default_value("150"))
            ("margin", "Spacing between images in pixels for PDF", cxxopts::value<int>()->default_value("10"))
            ("layout-pad", "Layout padding for all sides in pixels", cxxopts::value<int>()->default_value("0"))
            ("layout-pad-top", "Layout padding top in pixels", cxxopts::value<int>())
            ("layout-pad-bottom", "Layout padding bottom in pixels", cxxopts::value<int>())
            ("layout-pad-left", "Layout padding left in pixels", cxxopts::value<int>())
            ("layout-pad-right", "Layout padding right in pixels", cxxopts::value<int>())
            ("cache-info", "Display LMDB cache and tile cache disk usage statistics")
            ("prune-cache", "Garbage-collect stale LMDB entries and enforce tile cache disk quota")
            ("clear-tiles", "Remove all cached tile pyramids from disk")
            ("v,verbose", "Enable verbose output")
            ;

        options.parse_positional({"inputs"});
        options.positional_help("[directory|files|globs...]");

        auto result = options.parse(argc, argv);

        if (result.count("help")) {
            std::cout << options.help() << std::endl;
            std::cout << "\nUsage Examples:\n";
            std::cout << "  # Launch interactive GUI viewer for a directory:\n";
            std::cout << "  picexplore /path/to/photos\n\n";
            std::cout << "  # View only images in the current directory (non-recursive):\n";
            std::cout << "  picexplore -n\n\n";
            std::cout << "  # View specific files or glob patterns:\n";
            std::cout << "  picexplore *.jpg \"subdir/*.png\"\n\n";
            std::cout << "  # Batch scan directory headlessly into database:\n";
            std::cout << "  picexplore --scan /path/to/photos\n\n";
            std::cout << "  # Generate PDF gallery (Justified Grid) from database:\n";
            std::cout << "  picexplore --pdf gallery.pdf\n\n";
            std::cout << "  # Generate Flat Treemap PDF (with cushion shading):\n";
            std::cout << "  picexplore -d /path/to/photos --pdf treemap.pdf --layout treemap --style cushion\n\n";
            std::cout << "  # Generate Hierarchical Treemap PDF (Letter, Landscape, 300 DPI):\n";
            std::cout << "  picexplore -d /path/to/photos --pdf hier.pdf --layout hierarchical-treemap --orientation landscape\n\n";
            return 0;
        }

        std::vector<std::string> raw_inputs;
        if (result.count("directory")) {
            raw_inputs.push_back(result["directory"].as<std::string>());
        }
        if (result.count("glob")) {
            const auto& globs = result["glob"].as<std::vector<std::string>>();
            raw_inputs.insert(raw_inputs.end(), globs.begin(), globs.end());
        }
        if (result.count("inputs")) {
            const auto& pos = result["inputs"].as<std::vector<std::string>>();
            raw_inputs.insert(raw_inputs.end(), pos.begin(), pos.end());
        }
        bool no_recurse = result.count("no-recurse") > 0;
        bool no_containers = result.count("no-containers") > 0;
        bool no_pdfs = no_containers || result.count("no-pdfs") > 0;
        bool no_office = no_containers || result.count("no-office") > 0;
        bool no_archives = no_containers || result.count("no-archives") > 0;
        std::string explicit_db = result.count("database") ? result["database"].as<std::string>() : "";
        bool verbose = result.count("verbose") > 0;

        // Mode 0: Cache Maintenance CLI (--cache-info / --prune-cache / --clear-tiles)
        if (result.count("cache-info") || result.count("prune-cache") || result.count("clear-tiles")) {
            auto format_bytes = [](uint64_t bytes) -> std::string {
                std::ostringstream oss;
                oss << std::fixed << std::setprecision(1);
                if (bytes >= 1024ULL * 1024 * 1024) {
                    oss << (static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0)) << " GB";
                } else if (bytes >= 1024ULL * 1024) {
                    oss << (static_cast<double>(bytes) / (1024.0 * 1024.0)) << " MB";
                } else if (bytes >= 1024ULL) {
                    oss << (static_cast<double>(bytes) / 1024.0) << " KB";
                } else {
                    oss << bytes << " B";
                }
                return oss.str();
            };

            AppSettings settings;
            settings.load();
            const std::string cache_dir = AppSettings::get_cache_dir();
            const std::string tiles_dir = (fs::path(cache_dir) / "tiles").string();
            const std::string target_dir = raw_inputs.empty() ? "" : raw_inputs[0];
            const std::string db_path = AppSettings::resolve_db_path(explicit_db, target_dir);

            if (result.count("clear-tiles")) {
                const uint64_t freed = TileManager::clear_disk_cache(tiles_dir);
                std::cout << "Cleared tile cache (" << tiles_dir << "): freed "
                          << format_bytes(freed) << std::endl;
            }

            if (result.count("prune-cache")) {
                DatabaseManager db;
                if (!db.open(db_path)) {
                    std::cerr << "Error: Could not open database: " << db_path << std::endl;
                    return 1;
                }
                int last_checked = 0, last_total = 0;
                const int pruned = db.garbage_collect(
                    tiles_dir,
                    [&](int checked, int total, int) {
                        last_checked = checked;
                        last_total = total;
                    });
                if (pruned < 0) {
                    std::cerr << "Error: Database garbage collection failed." << std::endl;
                    return 1;
                }
                std::cout << "Database GC (" << db_path << "): checked " << last_checked
                          << "/" << last_total << ", pruned " << pruned << " stale entries." << std::endl;

                if (settings.tile_cache_max_mb > 0) {
                    const uint64_t quota_bytes = static_cast<uint64_t>(settings.tile_cache_max_mb) * 1024ULL * 1024ULL;
                    const uint64_t freed = TileManager::enforce_disk_cache_quota(tiles_dir, quota_bytes);
                    std::cout << "Tile cache quota (" << settings.tile_cache_max_mb
                              << " MB): reclaimed " << format_bytes(freed) << std::endl;
                } else {
                    std::cout << "Tile cache quota: Unlimited (no eviction performed)" << std::endl;
                }
            }

            if (result.count("cache-info")) {
                uint64_t db_bytes = 0;
                std::error_code ec;
                if (fs::is_directory(db_path, ec)) {
                    for (const auto& entry : fs::recursive_directory_iterator(
                             db_path, fs::directory_options::skip_permission_denied, ec)) {
                        if (ec) { ec.clear(); continue; }
                        std::error_code f_ec;
                        if (entry.is_regular_file(f_ec) && !f_ec) {
                            auto sz = entry.file_size(f_ec);
                            if (!f_ec) db_bytes += sz;
                        }
                    }
                } else if (fs::is_regular_file(db_path, ec)) {
                    db_bytes = fs::file_size(db_path, ec);
                }

                const auto tile_stats = TileManager::inspect_disk_cache(tiles_dir);
                std::cout << "Cache Directory: " << cache_dir << "\n";
                std::cout << "LMDB Database:   " << db_path << " (" << format_bytes(db_bytes) << ")\n";
                std::cout << "Tile Cache:      " << tiles_dir << " ("
                          << tile_stats.pyramid_count << " pyramids, "
                          << tile_stats.file_count << " files, "
                          << format_bytes(tile_stats.total_bytes) << ")\n";
                if (settings.tile_cache_max_mb > 0) {
                    std::cout << "Tile Limit:      " << settings.tile_cache_max_mb << " MB\n";
                } else {
                    std::cout << "Tile Limit:      Unlimited\n";
                }
            }
            return 0;
        }

        // Mode 1: Headless Directory / File Scan
        if (result.count("scan")) {
            if (raw_inputs.empty() && !no_recurse) {
                std::cerr << "Error: Must specify a directory or files to scan (e.g. picexplore --scan /path/to/photos)" << std::endl;
                return 1;
            }
            InputSelection selection = resolve_input_targets(raw_inputs, no_recurse, "",
                                                             !no_pdfs, !no_office, !no_archives);
            if (!selection.error.empty()) {
                std::cerr << "Error: " << selection.error << std::endl;
                return 1;
            }
            std::string db_path = AppSettings::resolve_db_path(explicit_db, selection.root_directory);
            return run_headless_scan(selection, db_path, verbose);
        }

        // Mode 2: Headless PDF Export
        if (result.count("pdf")) {
            std::string pdf_path = result["pdf"].as<std::string>();

            std::string layout_str = result["layout"].as<std::string>();
            std::string metric_str = result["metric"].as<std::string>();
            std::string style_str = result["style"].as<std::string>();
            std::string paper_str = result["paper-size"].as<std::string>();
            std::string orient_str = result["orientation"].as<std::string>();
            double page_margin = result["page-margin"].as<double>();
            double dpi = result["dpi"].as<double>();

            int row_height = result["row-height"].as<int>();
            int margin = result["margin"].as<int>();
            int layout_pad_default = result["layout-pad"].as<int>();
            int pad_top = result.count("layout-pad-top") ? result["layout-pad-top"].as<int>() : layout_pad_default;
            int pad_bottom = result.count("layout-pad-bottom") ? result["layout-pad-bottom"].as<int>() : layout_pad_default;
            int pad_left = result.count("layout-pad-left") ? result["layout-pad-left"].as<int>() : layout_pad_default;
            int pad_right = result.count("layout-pad-right") ? result["layout-pad-right"].as<int>() : layout_pad_default;

            PDFOptions pdf_options;
            pdf_options.row_height = row_height;
            pdf_options.margin = margin;
            pdf_options.pad_top = pad_top;
            pdf_options.pad_bottom = pad_bottom;
            pdf_options.pad_left = pad_left;
            pdf_options.pad_right = pad_right;
            pdf_options.page_margin_inches = page_margin;
            pdf_options.page_dpi = dpi;

            // Paper Size
            const std::string p_lower = view_config::to_lower_ascii(paper_str);
            if (p_lower == "letter") pdf_options.set_paper_preset(PaperSize::LETTER);
            else if (p_lower == "legal") pdf_options.set_paper_preset(PaperSize::LEGAL);
            else if (p_lower == "tabloid") pdf_options.set_paper_preset(PaperSize::TABLOID);
            else if (p_lower == "a4") pdf_options.set_paper_preset(PaperSize::A4);
            else if (p_lower == "a3") pdf_options.set_paper_preset(PaperSize::A3);
            else if (p_lower == "a2") pdf_options.set_paper_preset(PaperSize::A2);
            else if (p_lower == "a1") pdf_options.set_paper_preset(PaperSize::A1);
            else {
                std::cerr << "Error: Unknown --paper-size '" << paper_str
                          << "' (expected: letter, legal, tabloid, a4, a3, a2, a1)" << std::endl;
                return 1;
            }

            // Orientation
            const std::string o_lower = view_config::to_lower_ascii(orient_str);
            if (o_lower == "portrait") pdf_options.orientation = PageOrientation::PORTRAIT;
            else if (o_lower == "landscape") pdf_options.orientation = PageOrientation::LANDSCAPE;
            else {
                std::cerr << "Error: Unknown --orientation '" << orient_str
                          << "' (expected: portrait, landscape)" << std::endl;
                return 1;
            }

            // Layout
            if (!view_config::parse_layout_type(layout_str, pdf_options.layout_type)) {
                std::cerr << "Error: Unknown --layout '" << layout_str
                          << "' (expected: justified, treemap, hierarchical-treemap)" << std::endl;
                return 1;
            }

            // Treemap Metric
            if (!view_config::parse_treemap_metric(metric_str, pdf_options.treemap_metric)) {
                std::cerr << "Error: Unknown --metric '" << metric_str
                          << "' (expected: file-size, pixel-area, duplicate-count, equal-size)" << std::endl;
                return 1;
            }

            // Treemap Render Style
            const std::string s_lower = view_config::to_lower_ascii(style_str);
            if (s_lower == "thumbnails" || s_lower == "all-thumbnails" || s_lower == "all_thumbnails") {
                pdf_options.treemap_render_style = PDFTreemapRenderStyle::ALL_THUMBNAILS;
            } else if (s_lower == "cushion" || s_lower == "cushion-treemap" || s_lower == "cushion_treemap") {
                pdf_options.treemap_render_style = PDFTreemapRenderStyle::CUSHION_TREEMAP;
            } else if (s_lower == "file-type-colors" || s_lower == "file_type_colors" || s_lower == "colors" || s_lower == "color") {
                pdf_options.treemap_render_style = PDFTreemapRenderStyle::FILE_TYPE_COLORS;
            } else {
                std::cerr << "Error: Unknown --style '" << style_str
                          << "' (expected: thumbnails, cushion, file-type-colors)" << std::endl;
                return 1;
            }

            // Compression
            const std::string comp_str = result["compression"].as<std::string>();
            const std::string c_lower = view_config::to_lower_ascii(comp_str);
            if (c_lower == "jpeg" || c_lower == "jpg" || c_lower == "dct" || c_lower == "dctdecode") {
                pdf_options.compression = PDFCompression::JPEG;
            } else if (c_lower == "flate" || c_lower == "flatedecode" || c_lower == "lossless" || c_lower == "zlib") {
                pdf_options.compression = PDFCompression::FLATE;
            } else {
                std::cerr << "Error: Unknown --compression '" << comp_str
                          << "' (expected: jpeg, flate)" << std::endl;
                return 1;
            }

            pdf_options.deduplicate_flat_views = (result.count("deduplicate") > 0);
            pdf_options.show_container_labels = (result.count("no-container-labels") == 0);
            InputSelection pdf_sel;
            pdf_sel.include_pdfs = !no_pdfs;
            pdf_sel.include_office = !no_office;
            pdf_sel.include_archives = !no_archives;
            if (!raw_inputs.empty() || no_recurse) {
                pdf_sel = resolve_input_targets(raw_inputs, no_recurse, "",
                                                !no_pdfs, !no_office, !no_archives);
                if (!pdf_sel.error.empty()) {
                    std::cerr << "Error: " << pdf_sel.error << std::endl;
                    return 1;
                }
            }
            if (result.count("root-dir")) {
                pdf_options.root_directory = normalize_path(result["root-dir"].as<std::string>());
            } else {
                pdf_options.root_directory = pdf_sel.root_directory;
            }

            std::string db_path = AppSettings::resolve_db_path(explicit_db, pdf_sel.root_directory);
            return run_headless_pdf(pdf_path, pdf_sel, db_path, pdf_options, verbose);
        }

        // Mode 3: Interactive GUI Viewer (Default)
        AppSettings settings;
        settings.load();

        InputSelection selection = resolve_input_targets(raw_inputs, no_recurse, ".",
                                                         !no_pdfs, !no_office, !no_archives);
        if (!selection.error.empty()) {
            std::cerr << "Error: " << selection.error << std::endl;
            return 1;
        }

        Fl::visual(FL_DOUBLE | FL_RGB);
        Fl::background(40, 40, 40);
        Fl::foreground(220, 220, 220);
        Fl::background2(28, 28, 28);

        int win_w = (settings.window_width >= 300) ? settings.window_width : 1024;
        int win_h = (settings.window_height >= 200) ? settings.window_height : 768;

        MainWindow win(win_w, win_h, "PicExplore", selection.root_directory, explicit_db);
        win.set_scan_scope(selection.recursive, selection.files);
        if (no_pdfs) win.set_include_pdfs(false);
        if (no_office) win.set_include_office(false);
        if (no_archives) win.set_include_archives(false);
        if (settings.save_window_size && settings.window_x >= 0 && settings.window_y >= 0) {
            win.position(settings.window_x, settings.window_y);
        }
        win.show();
        win.start();

        return Fl::run();

    } catch (const cxxopts::exceptions::exception& e) {
        std::cerr << "Error parsing options: " << e.what() << std::endl;
        return 1;
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << std::endl;
        return 1;
    }
}
