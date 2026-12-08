/*
 * file_discovery.cpp - Input target resolution, directory scanning, and glob expansion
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
#include "platform.h"
#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include <glob.h>
#include <fnmatch.h>
#include <unordered_set>

namespace {
bool has_glob_chars(const std::string& s) {
    return s.find_first_of("*?[{") != std::string::npos;
}

void collect_directory_images(const std::string& dir, bool recursive,
                              bool include_pdfs, bool include_office, bool include_archives,
                              std::vector<std::string>& out,
                              std::unordered_set<std::string>& seen) {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto accepts = [&](const std::string& p) {
        if (is_cache_or_db_path(p)) return false;
        if (is_image_file(p)) return true;
        const ContainerKind ck = classify_container_file(p);
        if (ck == ContainerKind::Djvu) return true;
        if (ck == ContainerKind::Pdf) return include_pdfs;
        if (ck == ContainerKind::OfficeZip || ck == ContainerKind::LegacyDoc) return include_office;
        if (ck == ContainerKind::Archive) return include_archives;
        return false;
    };
    if (recursive) {
        fs::recursive_directory_iterator it(dir, fs::directory_options::none, ec), end;
        while (it != end && !ec) {
            const auto& entry = *it;
            std::string p = entry.path().lexically_normal().string();
            std::error_code type_ec;
            if (entry.is_directory(type_ec)) {
                if (is_cache_or_db_path(p) ||
                    is_ignored_directory_name(entry.path().filename().string())) {
                    it.disable_recursion_pending();
                }
            } else if (entry.is_regular_file(type_ec)) {
                if (accepts(p)) {
                    std::string norm = normalize_path(p);
                    if (seen.insert(norm).second) out.push_back(norm);
                }
            }
            it.increment(ec);
        }
    } else {
        fs::directory_iterator it(dir, fs::directory_options::none, ec), end;
        while (it != end && !ec) {
            const auto& entry = *it;
            std::string p = entry.path().lexically_normal().string();
            std::error_code type_ec;
            if (entry.is_regular_file(type_ec) && accepts(p)) {
                std::string norm = normalize_path(p);
                if (seen.insert(norm).second) out.push_back(norm);
            }
            it.increment(ec);
        }
    }
}

void expand_glob_pattern(const std::string& pattern, std::vector<std::string>& matches) {
    namespace fs = std::filesystem;
    size_t dstar = pattern.find("**");
    if (dstar != std::string::npos) {
        std::string prefix = pattern.substr(0, dstar);
        size_t slash = prefix.find_last_of("/\\");
        std::string base_dir = (slash == std::string::npos) ? "." : (slash == 0 ? "/" : prefix.substr(0, slash));
        std::string rel_pat = (slash == std::string::npos) ? pattern : pattern.substr(slash + 1);
        std::string zero_sub_pat = rel_pat;
        size_t ds_pos = 0;
        while ((ds_pos = zero_sub_pat.find("**/", ds_pos)) != std::string::npos) {
            zero_sub_pat.erase(ds_pos, 3);
        }

        std::error_code ec;
        fs::recursive_directory_iterator it(base_dir, fs::directory_options::none, ec), end;
        while (it != end && !ec) {
            std::string full = it->path().lexically_normal().string();
            if (is_cache_or_db_path(full)) {
                std::error_code tec;
                if (it->is_directory(tec)) it.disable_recursion_pending();
                it.increment(ec);
                continue;
            }
            {
                std::error_code tec;
                if (it->is_directory(tec) &&
                    is_ignored_directory_name(it->path().filename().string())) {
                    it.disable_recursion_pending();
                    it.increment(ec);
                    continue;
                }
            }
            std::string rel = fs::path(full).lexically_relative(base_dir).string();
            if (fnmatch(rel_pat.c_str(), rel.c_str(), 0) == 0 ||
                fnmatch(zero_sub_pat.c_str(), rel.c_str(), 0) == 0) {
                matches.push_back(full);
            }
            it.increment(ec);
        }
        return;
    }

    std::vector<std::string> glob_matches;
    if (platform::expand_glob(pattern, glob_matches)) {
        matches.insert(matches.end(),
                       std::make_move_iterator(glob_matches.begin()),
                       std::make_move_iterator(glob_matches.end()));
    }
}

std::string common_parent_directory(const std::vector<std::string>& files) {
    namespace fs = std::filesystem;
    if (files.empty()) return normalize_path(".");
    fs::path common = fs::path(files[0]).parent_path();
    for (size_t i = 1; i < files.size(); ++i) {
        fs::path p = fs::path(files[i]).parent_path();
        fs::path prefix;
        auto it1 = common.begin();
        auto it2 = p.begin();
        while (it1 != common.end() && it2 != p.end() && *it1 == *it2) {
            prefix /= *it1;
            ++it1;
            ++it2;
        }
        common = prefix;
    }
    return common.empty() ? normalize_path(".") : common.lexically_normal().string();
}
} // namespace

InputSelection resolve_input_targets(const std::vector<std::string>& raw_inputs,
                                     bool no_recurse,
                                     const std::string& fallback_directory,
                                     bool include_pdfs,
                                     bool include_office,
                                     bool include_archives) {
    namespace fs = std::filesystem;
    InputSelection sel;
    sel.recursive = !no_recurse;
    sel.include_pdfs = include_pdfs;
    sel.include_office = include_office;
    sel.include_archives = include_archives;

    if (raw_inputs.empty()) {
        sel.explicit_selection = false;
        std::string dir = (!no_recurse && !fallback_directory.empty()) ? fallback_directory : ".";
        std::error_code ec;
        if (!fs::exists(dir, ec) || !fs::is_directory(dir, ec)) {
            sel.error = "Directory does not exist: " + dir;
            return sel;
        }
        sel.root_directory = normalize_path(dir);
        return sel;
    }

    if (raw_inputs.size() == 1) {
        std::error_code ec;
        if (fs::exists(raw_inputs[0], ec) && fs::is_directory(raw_inputs[0], ec)) {
            sel.root_directory = normalize_path(raw_inputs[0]);
            sel.explicit_selection = false;
            return sel;
        }
    }

    sel.explicit_selection = true;
    std::unordered_set<std::string> seen;
    auto accepts_file = [&](const std::string& p) {
        if (is_cache_or_db_path(p)) return false;
        if (is_image_file(p)) return true;
        const ContainerKind ck = classify_container_file(p);
        if (ck == ContainerKind::Djvu) return true;
        if (ck == ContainerKind::Pdf) return include_pdfs;
        if (ck == ContainerKind::OfficeZip || ck == ContainerKind::LegacyDoc) return include_office;
        if (ck == ContainerKind::Archive) return include_archives;
        return false;
    };

    for (const auto& arg : raw_inputs) {
        std::error_code ec;
        // Always check literal path existence first so paths with '[' or '{' open directly.
        if (fs::exists(arg, ec)) {
            if (fs::is_regular_file(arg, ec)) {
                if (accepts_file(arg)) {
                    std::string norm = normalize_path(arg);
                    if (seen.insert(norm).second) sel.files.push_back(norm);
                }
            } else if (fs::is_directory(arg, ec)) {
                collect_directory_images(normalize_path(arg), !no_recurse,
                                         include_pdfs, include_office, include_archives, sel.files, seen);
            }
        } else {
            std::vector<std::string> matches;
            expand_glob_pattern(arg, matches);
            if (matches.empty() && !has_glob_chars(arg)) {
                sel.error = "Path does not exist: " + arg;
                return sel;
            }
            for (const auto& m : matches) {
                std::error_code mec;
                if (fs::is_regular_file(m, mec)) {
                    if (accepts_file(m)) {
                        std::string norm = normalize_path(m);
                        if (seen.insert(norm).second) sel.files.push_back(norm);
                    }
                } else if (fs::is_directory(m, mec)) {
                    collect_directory_images(normalize_path(m), !no_recurse,
                                             include_pdfs, include_office, include_archives, sel.files, seen);
                }
            }
        }
    }

    std::sort(sel.files.begin(), sel.files.end());
    if (sel.files.empty()) {
        sel.error = "No matching image files found.";
        return sel;
    }
    sel.root_directory = common_parent_directory(sel.files);
    return sel;
}
