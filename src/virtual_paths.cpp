/*
 * virtual_paths.cpp - Container classification, virtual paths, and image extension matching
 *
 * Copyright (c) 2025 Clifford Yapp
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#include "utils.h"
#include "pdf_image_provider.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace {

std::string lower_ascii_sv(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

bool ends_with_ci(std::string_view s, const char* suffix) {
    const size_t sl = std::strlen(suffix);
    if (s.size() < sl) return false;
    const size_t off = s.size() - sl;
    for (size_t i = 0; i < sl; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[off + i])) !=
            std::tolower(static_cast<unsigned char>(suffix[i]))) {
            return false;
        }
    }
    return true;
}

bool is_raster_image_ext_lower(std::string_view ext) {
    return ext == "jpg" || ext == "jpeg" || ext == "png" || ext == "bmp" ||
           ext == "tga" || ext == "webp" || ext == "tif" || ext == "tiff" ||
           ext == "gif" || ext == "ppm" || ext == "pgm" || ext == "pnm" ||
           ext == "psd" || ext == "hdr" || ext == "djvu" || ext == "djv" ||
           ext == "svg" ||
           ext == "dng" || ext == "cr2" || ext == "cr3" || ext == "nef" ||
           ext == "arw" || ext == "orf" || ext == "rw2" || ext == "pef" ||
           ext == "srw" || ext == "raf"
#ifdef PICEXPLORE_HAVE_OPENJPEG
           || ext == "jp2" || ext == "j2k" || ext == "j2c" || ext == "jpx"
#endif
#ifdef PICEXPLORE_HAVE_AVIF
           || ext == "avif"
#endif
#ifdef PICEXPLORE_HAVE_JXL
           || ext == "jxl"
#endif
#ifdef PICEXPLORE_HAVE_HEIF
           || ext == "heic" || ext == "heif" || ext == "hif"
#ifndef PICEXPLORE_HAVE_AVIF
           || ext == "avif"
#endif
#endif
           ;
}

} // namespace

ContainerKind classify_container_file(const std::string& filepath) {
    std::string_view p(filepath);
    while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.remove_suffix(1);
    size_t slash = p.find_last_of("/\\");
    std::string_view name = (slash == std::string_view::npos) ? p : p.substr(slash + 1);
    if (name.size() < 4) return ContainerKind::NotContainer;

    if (ends_with_ci(name, ".pdf")) return ContainerKind::Pdf;
    if (ends_with_ci(name, ".djvu") || ends_with_ci(name, ".djv")) return ContainerKind::Djvu;

    // Office & Ebook ZIP containers (including OpenOffice 1.x XML-in-ZIP .sxw/.sxi/.sxc/.sxd)
    if (ends_with_ci(name, ".odt") || ends_with_ci(name, ".odp") ||
        ends_with_ci(name, ".ods") || ends_with_ci(name, ".odg") ||
        ends_with_ci(name, ".docx") || ends_with_ci(name, ".pptx") ||
        ends_with_ci(name, ".xlsx") || ends_with_ci(name, ".epub") ||
        ends_with_ci(name, ".sxw") || ends_with_ci(name, ".sxi") ||
        ends_with_ci(name, ".sxc") || ends_with_ci(name, ".sxd")) {
        return ContainerKind::OfficeZip;
    }

#ifdef PICEXPLORE_HAVE_LIBREOFFICEKIT
    // Legacy & non-ZIP Office/LibreOffice documents handled via isolated picexplore-lok-helper
    if (ends_with_ci(name, ".doc") || ends_with_ci(name, ".dot") ||
        ends_with_ci(name, ".ppt") || ends_with_ci(name, ".pps") ||
        ends_with_ci(name, ".xls") || ends_with_ci(name, ".xlt") ||
        ends_with_ci(name, ".rtf") || ends_with_ci(name, ".wpd") ||
        ends_with_ci(name, ".pub") || ends_with_ci(name, ".vsd") ||
        ends_with_ci(name, ".vsdx") || ends_with_ci(name, ".pages") ||
        ends_with_ci(name, ".key") || ends_with_ci(name, ".numbers") ||
        ends_with_ci(name, ".cdr") || ends_with_ci(name, ".abw")) {
        return ContainerKind::LegacyDoc;
    }
#endif

    // Random-access ZIP archives
    if (ends_with_ci(name, ".zip") || ends_with_ci(name, ".cbz")) {
        return ContainerKind::Archive;
    }

#ifdef PICEXPLORE_HAVE_LIBARCHIVE
    // Sequential / libarchive archives
    if (ends_with_ci(name, ".tar.gz") || ends_with_ci(name, ".tgz") ||
        ends_with_ci(name, ".tar.bz2") || ends_with_ci(name, ".tbz2") ||
        ends_with_ci(name, ".tar.xz") || ends_with_ci(name, ".txz") ||
        ends_with_ci(name, ".tar.zst") || ends_with_ci(name, ".tzst") ||
        ends_with_ci(name, ".tar") || ends_with_ci(name, ".7z") ||
        ends_with_ci(name, ".cbt")) {
        return ContainerKind::Archive;
    }
#endif

    return ContainerKind::NotContainer;
}

bool is_pdf_file(const std::string& filepath) {
    return classify_container_file(filepath) == ContainerKind::Pdf;
}

bool is_djvu_file(const std::string& filepath) {
    return classify_container_file(filepath) == ContainerKind::Djvu;
}

bool is_tiff_file(const std::string& filepath) {
    std::string_view p(filepath);
    while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.remove_suffix(1);
    return ends_with_ci(p, ".tif") || ends_with_ci(p, ".tiff");
}

bool is_office_container_file(const std::string& filepath) {
    const ContainerKind ck = classify_container_file(filepath);
    return ck == ContainerKind::OfficeZip || ck == ContainerKind::LegacyDoc;
}

bool is_archive_file(const std::string& filepath) {
    return classify_container_file(filepath) == ContainerKind::Archive;
}

bool is_container_file(const std::string& filepath) {
    return classify_container_file(filepath) != ContainerKind::NotContainer;
}

bool is_sequential_archive_file(const std::string& filepath) {
    if (classify_container_file(filepath) != ContainerKind::Archive) return false;
    std::string_view p(filepath);
    while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.remove_suffix(1);
    return !(ends_with_ci(p, ".zip") || ends_with_ci(p, ".cbz"));
}

std::string container_badge_label(const std::string& filepath) {
    std::string_view p(filepath);
    while (!p.empty() && (p.back() == '/' || p.back() == '\\')) p.remove_suffix(1);
    size_t slash = p.find_last_of("/\\");
    std::string_view name = (slash == std::string_view::npos) ? p : p.substr(slash + 1);
    if (ends_with_ci(name, ".tar.gz"))  return "TAR.GZ";
    if (ends_with_ci(name, ".tar.bz2")) return "TAR.BZ2";
    if (ends_with_ci(name, ".tar.xz"))  return "TAR.XZ";
    if (ends_with_ci(name, ".tar.zst")) return "TAR.ZST";
    size_t dot = name.find_last_of('.');
    if (dot != std::string_view::npos && dot + 1 < name.size()) {
        std::string badge;
        for (char c : name.substr(dot + 1)) {
            badge.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        }
        return badge;
    }
    return "DIR";
}

std::string make_virtual_pdf_path(const std::string& pdf_path, int page, int obj_num, const std::string& ext) {
    std::string base = pdf_path;
    while (base.size() > 1 && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    std::string clean_ext;
    for (char c : ext) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            clean_ext.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
    }
    if (clean_ext.empty()) clean_ext = "png";
    char leaf[96];
    if (is_pdf_mosaic_id(obj_num)) {
        const int mp = pdf_mosaic_page(obj_num);
        const int mg = pdf_mosaic_group(obj_num) + 1;
        snprintf(leaf, sizeof(leaf), "/p%04d_mosaic%02d.%s",
                 std::max(1, page > 0 ? page : mp), mg, clean_ext.c_str());
    } else {
        snprintf(leaf, sizeof(leaf), "/p%04d_obj%04d.%s",
                 std::max(0, page), std::max(0, obj_num), clean_ext.c_str());
    }
    return base + leaf;
}

std::string make_virtual_djvu_path(const std::string& djvu_path, int page) {
    std::string base = djvu_path;
    while (base.size() > 1 && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    char leaf[32];
    snprintf(leaf, sizeof(leaf), "/p%04d.djvu", std::max(1, page));
    return base + leaf;
}

std::string make_virtual_tiff_path(const std::string& tiff_path, int page) {
    std::string base = tiff_path;
    while (base.size() > 1 && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    char leaf[32];
    snprintf(leaf, sizeof(leaf), "/p%04d.tif", std::max(1, page));
    return base + leaf;
}

std::string make_virtual_archive_path(const std::string& container_path, const std::string& member_path) {
    std::string base = container_path;
    while (base.size() > 1 && (base.back() == '/' || base.back() == '\\')) {
        base.pop_back();
    }
    std::string rel = member_path;
    std::replace(rel.begin(), rel.end(), '\\', '/');
    while (!rel.empty() && rel.front() == '/') rel.erase(rel.begin());
    return base + "/" + rel;
}

VirtualImagePath parse_virtual_image_path(const std::string& filepath) {
    VirtualImagePath out;
    std::string_view sv(filepath);
    if (sv.size() < 6) return out;

    // 1. Fast check for PDF virtual path (<pdf_path>/pNNNN_objMMMM.ext)
    size_t last_slash = sv.find_last_of("/\\");
    if (last_slash != std::string_view::npos && last_slash >= 4 && last_slash + 1 < sv.size()) {
        std::string_view parent = sv.substr(0, last_slash);
        if (ends_with_ci(parent, ".pdf")) {
            std::string_view leaf = sv.substr(last_slash + 1);
            if (leaf.size() >= 9 && leaf[0] == 'p') {
                size_t pos = 1;
                int page = 0;
                size_t page_digits = 0;
                while (pos < leaf.size() && std::isdigit(static_cast<unsigned char>(leaf[pos]))) {
                    if (page_digits > 8) break;
                    page = page * 10 + (leaf[pos] - '0');
                    ++pos;
                    ++page_digits;
                }
                const bool is_obj = (page_digits > 0 && page_digits <= 8 && pos + 4 < leaf.size() &&
                                     leaf.compare(pos, 4, "_obj") == 0);
                const bool is_mosaic = (!is_obj && page_digits > 0 && page_digits <= 8 && pos + 7 < leaf.size() &&
                                        leaf.compare(pos, 7, "_mosaic") == 0);
                if (is_obj || is_mosaic) {
                    pos += is_obj ? 4 : 7;
                    int id_val = 0;
                    size_t id_digits = 0;
                    while (pos < leaf.size() && std::isdigit(static_cast<unsigned char>(leaf[pos]))) {
                        if (id_digits > 9) break;
                        id_val = id_val * 10 + (leaf[pos] - '0');
                        ++pos;
                        ++id_digits;
                    }
                    const bool valid_id = is_obj
                        ? (id_digits > 0 && id_digits <= 9 && id_val > 0)
                        : (id_digits > 0 && id_digits <= 4 && id_val >= 1 && id_val <= 64 && page > 0);
                    if (valid_id && pos < leaf.size() && leaf[pos] == '.') {
                        std::string_view ext = leaf.substr(pos + 1);
                        if (!ext.empty() && ext.size() <= 8) {
                            bool alnum = true;
                            std::string lower_ext;
                            lower_ext.reserve(ext.size());
                            for (char c : ext) {
                                if (!std::isalnum(static_cast<unsigned char>(c))) { alnum = false; break; }
                                lower_ext.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
                            }
                            if (alnum) {
                                out.is_virtual = true;
                                out.kind = ContainerKind::Pdf;
                                out.container_path.assign(parent.data(), parent.size());
                                out.page = page;
                                out.obj_num = is_obj ? id_val : make_pdf_mosaic_id(page, id_val - 1);
                                out.ext = std::move(lower_ext);
                                return out;
                            }
                        }
                    }
                }
            }
        } else if (ends_with_ci(parent, ".djvu") || ends_with_ci(parent, ".djv")) {
            std::string_view leaf = sv.substr(last_slash + 1);
            if (leaf.size() >= 7 && leaf[0] == 'p' && ends_with_ci(leaf, ".djvu")) {
                const size_t dot_pos = leaf.size() - 5;
                int page = 0;
                size_t digits = 0;
                bool all_digits = true;
                for (size_t i = 1; i < dot_pos; ++i) {
                    if (!std::isdigit(static_cast<unsigned char>(leaf[i])) || digits > 7) {
                        all_digits = false;
                        break;
                    }
                    page = page * 10 + (leaf[i] - '0');
                    ++digits;
                }
                if (all_digits && digits > 0 && page > 0) {
                    out.is_virtual = true;
                    out.kind = ContainerKind::Djvu;
                    out.container_path.assign(parent.data(), parent.size());
                    out.page = page;
                    out.ext = "djvu";
                    return out;
                }
            }
        } else if (ends_with_ci(parent, ".tif") || ends_with_ci(parent, ".tiff")) {
            std::string_view leaf = sv.substr(last_slash + 1);
            if (leaf.size() >= 6 && leaf[0] == 'p' && ends_with_ci(leaf, ".tif")) {
                const size_t dot_pos = leaf.size() - 4;
                int page = 0;
                size_t digits = 0;
                bool all_digits = true;
                for (size_t i = 1; i < dot_pos; ++i) {
                    if (!std::isdigit(static_cast<unsigned char>(leaf[i])) || digits > 7) {
                        all_digits = false;
                        break;
                    }
                    page = page * 10 + (leaf[i] - '0');
                    ++digits;
                }
                if (all_digits && digits > 0 && page > 0) {
                    out.is_virtual = true;
                    out.kind = ContainerKind::MultiTiff;
                    out.container_path.assign(parent.data(), parent.size());
                    out.page = page;
                    out.ext = "tif";
                    return out;
                }
            }
        }
    }

    // 2. Check for Office/Archive container prefix (<container_path>/<relative/member/img.ext>)
    // Only consider paths whose leaf has a supported raster image extension.
    if (last_slash == std::string_view::npos || last_slash + 1 >= sv.size()) return out;
    std::string_view leaf = sv.substr(last_slash + 1);
    size_t dot = leaf.find_last_of('.');
    if (dot == std::string_view::npos || dot + 1 >= leaf.size()) return out;
    std::string lower_ext = lower_ascii_sv(leaf.substr(dot + 1));
    if (!is_raster_image_ext_lower(lower_ext)) return out;

    size_t search = 0;
    while (search < sv.size()) {
        size_t sep = sv.find_first_of("/\\", search);
        if (sep == std::string_view::npos || sep + 1 >= sv.size()) break;
        if (sep >= 4) {
            std::string prefix(sv.data(), sep);
            const ContainerKind kind = classify_container_file(prefix);
            if (kind == ContainerKind::OfficeZip || kind == ContainerKind::LegacyDoc ||
                kind == ContainerKind::Archive) {
                std::string_view member = sv.substr(sep + 1);
                if (!member.empty() && member.find("..") == std::string_view::npos) {
                    out.is_virtual = true;
                    out.kind = kind;
                    out.container_path = std::move(prefix);
                    out.member_path.assign(member.data(), member.size());
                    std::replace(out.member_path.begin(), out.member_path.end(), '\\', '/');
                    out.ext = std::move(lower_ext);
                    return out;
                }
            }
        }
        search = sep + 1;
    }

    return out;
}

bool is_image_file(const std::string& filepath) {
    if (parse_virtual_image_path(filepath).is_virtual) return true;
    std::string_view p(filepath);
    size_t dot = p.find_last_of('.');
    if (dot == std::string_view::npos) return false;
    size_t slash = p.find_last_of("/\\");
    if (slash != std::string_view::npos && dot < slash) return false;
    std::string_view ext_view = p.substr(dot);
    if (ext_view.size() > 8) return false;
    char buf[9];
    for (size_t i = 0; i < ext_view.size(); ++i) {
        buf[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(ext_view[i])));
    }
    std::string_view ext(buf, ext_view.size());
    return (ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".bmp" ||
            ext == ".tga" || ext == ".webp" || ext == ".tif" || ext == ".tiff" ||
            ext == ".gif" || ext == ".ppm" || ext == ".pgm" || ext == ".pnm" ||
            ext == ".psd" || ext == ".hdr" || ext == ".svg" ||
            ext == ".dng" || ext == ".cr2" || ext == ".cr3" || ext == ".nef" ||
            ext == ".arw" || ext == ".orf" || ext == ".rw2" || ext == ".pef" ||
            ext == ".srw" || ext == ".raf"
#ifdef PICEXPLORE_HAVE_OPENJPEG
            || ext == ".jp2" || ext == ".j2k" || ext == ".j2c" || ext == ".jpx"
#endif
#ifdef PICEXPLORE_HAVE_AVIF
            || ext == ".avif"
#endif
#ifdef PICEXPLORE_HAVE_JXL
            || ext == ".jxl"
#endif
#ifdef PICEXPLORE_HAVE_HEIF
            || ext == ".heic" || ext == ".heif" || ext == ".hif"
#ifndef PICEXPLORE_HAVE_AVIF
            || ext == ".avif"
#endif
#endif
            );
}
