# picexplore

![PicExplore GUI viewing NARA images with hierarchical treemap](doc/nara_hierarchy_treemap.png)
*Hierarchical (Nested) Treemap: multi-level directory clustering with depth-themed container frames, folder headers, and square thumbnail mosaics.*

![PicExplore GUI viewing NARA images with flat treemap](doc/nara_treemap.png)
*Flat Squarified Treemap: full-collection thumbnail mosaic proportionally weighted by file size or pixel dimensions.*

![PicExplore GUI viewing NARA images with default justified layout](doc/nara_example.png)
*Justified Grid Layout: fluid, multi-resolution row-based photo gallery.*

![PicExplore GUI viewing NARA images with SIFT sorting order](doc/nara_sift.png)
*Justified Grid Layout: SIFT image similarity sorting.*

![PicExplore GUI viewing large NARA image](doc/nara_large_image_viewing.png)
*Single-Image Deep Zoom: full-resolution inspection with level-of-detail (LOD) tiling and interactive minimap navigator.*

---

**PicExplore** is a high-performance, lightweight image browser and PDF gallery generator for local photo collections.

It combines an interactive FLTK GUI featuring Flickr-style justified layouts, flat and hierarchical squarified treemaps with high-throughput headless batch tools backed by an embedded LMDB database.

---

## Quick Start

### 1. Interactive GUI Viewer (Default)
Explore and browse an image directory or specific files interactively:
```bash
# Browse directory recursively (default)
picexplore /path/to/photos

# Browse current directory non-recursively
picexplore -n /path/to/photos

# Browse specific image files, PDF documents, or glob patterns
picexplore *.jpg report.pdf "vacation/**/*.png"

# Skip scanning images embedded inside PDFs, Office docs, or archives
picexplore --no-pdfs /path/to/documents
picexplore --no-office --no-archives /path/to/mixed_folder
picexplore --no-containers /path/to/plain_images_only
```

### 2. Headless Batch Scanner
Scan an image collection and build or update the thumbnail database without launching the GUI:
```bash
picexplore --scan /path/to/photos
```

### 3. PDF Gallery Generator
Generate multi-page contact sheets directly from a directory or existing database:
```bash
# Export standard justified grid PDF
picexplore -d /path/to/photos --pdf gallery.pdf

# Export Flat Treemap PDF with 3D cushion shading
picexplore -d /path/to/photos --pdf treemap.pdf --layout treemap --style cushion

# Export Hierarchical Treemap PDF (Letter, Landscape, 300 DPI)
picexplore -d /path/to/photos --pdf hier.pdf --layout hierarchical-treemap --orientation landscape --paper-size letter
```

---

## Key Features

- **Triple Interactive Layouts**:
  - **Fluid Justified Grid** (<kbd>Ctrl+1</kbd>): Dynamically arranges photos in clean, aesthetic rows using an optimized justified layout algorithm. Includes scroll-anchored zooming to prevent visual drift during row resizing.
  - **Flat Squarified Treemap** (<kbd>Ctrl+2</kbd>): Visualizes all photos in a flat 2D squarified treemap with zero-allocation $O(1)$ ratio evaluations (<1 ms for 10,000+ items). Proportionally scales rectangles by **File Size** (bytes), **Pixel Area** (megapixels), **Duplicate Count**, or **Equal Size**.
  - **Hierarchical (Nested) Treemap** (<kbd>Ctrl+3</kbd>): Recursively clusters images by directory hierarchy into nested subfolder containers with depth-themed border frames and directory labels. Supports **interactive directory drill-down** (click any folder header to zoom in) and **parent directory navigation** (click the top parent bar to navigate back up).
- **SIFT Visual Similarity Search**:
  - Embedded, zero-dependency C++ SIFT feature engine (derived from VLFeat) compiled directly into the executable.
  - **Fast Mode**: Instant whole-collection similarity ranking using 64-dimensional L2-normalized global embeddings (combining color, gradient-orientation, spatial, and aspect cues) with cosine distance (<5 ms for thousands of images).
  - **High Accuracy Mode**: Two-stage coarse-to-fine search on large catalogs (>512 images): Stage 1 runs parallel 64-D global pre-filtering across the full collection to select the top-512 candidates, and Stage 2 performs parallel 128-D Root-SIFT keypoint matching (Lowe's ratio test) on those candidates. Small catalogs (≤512 images) run exact full matching across every image.
  - **Configurable Extraction Resolution**: Standard (256px) for fast general indexing or Fine Detail (512px) for intricate blueprints, drawings, and textures (cached independently per resolution in LMDB).
  - **Right-Click Instant Search**: Right-click any image in the collection to immediately sort the entire gallery by visual similarity.
- **Triple Treemap Visual Styles**:
  - **All Thumbnails** *(Default)*: Center-cropped square thumbnail mosaic rendered across all tiles down to 1px with customizable hierarchy density thresholds (1px to 32px).
  - **Cushion Treemap**: 3D shaded cushion treemap based on the classic van Wijk & van de Wetering algorithm, accumulating multi-level parabolic height profiles down the directory tree with real-time Lambertian diffuse lighting.
  - **File Type Colors**: Categorical color-coded cards with file extension badges (JPG, PNG, WebP, AVIF, JXL, HEIC, GIF, TIFF, JP2, PSD, BMP, PDF, DJVU, RAW, SVG) and a live status-bar color key.
- **Live Search, Filtering, EXIF Capture-Date Sort & Multi-Select**:
  - Compact toolbar search box (<kbd>Ctrl+F</kbd>) with multi-token case-insensitive filename/path matching, one-click format/state filter dropdown (`All types`, `JPG`, `PNG`, `WebP`, `TIFF`, `PDF`, `DjVu`, `JP2`, `AVIF`, `JXL`, `HEIC`, `GIF`, `PSD`, `BMP/PNM`, `RAW`, `SVG`, `Duplicates`, `Errors`), `Sort` &rarr; `Aspect Ratio` (Portrait/Landscape First), and `Sort` &rarr; `Date Taken (EXIF)` (indexed in LMDB with automatic filesystem mtime fallback).
  - Full keyboard gallery navigation (<kbd>Arrows</kbd>, <kbd>Home</kbd>/<kbd>End</kbd>, <kbd>Enter</kbd>/<kbd>Space</kbd>), multi-selection (<kbd>Ctrl+Click</kbd>, <kbd>Shift+Click</kbd>, <kbd>Shift+Arrows</kbd>, <kbd>Ctrl+A</kbd>, <kbd>Ctrl+C</kbd> to copy selected paths), and exporting either selected images or the current filtered view to PDF.
- **Animated GIF & WebP Playback**:
  - Multi-frame `.gif` and animated `.webp` files animate smoothly in single-image inspection mode with <kbd>Space</kbd> (Play/Pause) and <kbd>,</kbd>/<kbd>.</kbd> (frame step backward/forward) plus a live frame counter in the status bar.
- **Deep Zoom, LOD Tiling & LRU Disk Cache Quota**:
  - Smooth single-image inspection mode with multi-resolution mipmap pyramid (`z0..z7`) JPEG tile streaming for PNG, JPEG, Camera RAW embedded previews, TIFF (including multi-page TIFF pages), WebP, JPEG 2000 (`.jp2`), DjVu (via bounded-memory banded IW44 wavelet reconstruction), uncompressed BMP, and large embedded PDF images (`DCTDecode`, `CCITTFaxDecode`, `FlateDecode`, `JBIG2Decode`, `JPXDecode`, and reassembled stripped/tiled page mosaics) at extreme resolutions (tested on 60,000+ pixel blueprints, 29,700×16,500 JP2 maps, 70+ MP PDF engineering foldouts, panoramas, and aerial scans).
  - Automatic LRU tile disk cache quota (`tile_cache_max_mb`, default 4 GB, configurable to 1 GB / 4 GB / 8 GB / Unlimited in `File` &rarr; `Tile Cache Limit`), plus `File` &rarr; `Cache Info...`, `File` &rarr; `Clear Tile Cache`, and CLI maintenance flags (`--cache-info`, `--prune-cache`, `--clear-tiles`).
  - Viewport-clipped tile rendering with instant coarse-level fallback, smooth fixed-point bilinear interpolation for base overviews, and anti-aliased $2\times 2$ box downsampling for tiles to keep fine lines, text, and hatches razor sharp.
  - Bounded in-memory tile cache (384 MB / 512 tiles in RAM) with multi-threaded `libjpeg-turbo` tile decoding.
  - Interactive minimap navigator with draggable viewport indicator box and bounded panning.
- **Progressive Multi-Resolution Streaming**: Generates and loads thumbnails asynchronously across canonical resolution tiers (64px &rarr; 128px &rarr; 256px &rarr; 512px &rarr; 1024px &rarr; 2048px), prioritizing visible viewport regions.
- **Content-Based Deduplication**: Employs xxHash (XXH3 128-bit) content hashing to detect identical images across different folders or filenames without duplicate thumbnail generation. Includes a toggleable filter to hide redundant copies in flat views (GUI and PDF export) while keeping full duplicate paths accessible in the Info Panel.
- **Container-as-Directory Browsing (PDFs, DjVu, Office Docs & Archives)**:
  - Automatically treats `.pdf`, `.djvu`/`.djv`, modern Office/EPUB/OpenOffice 1.x ZIP documents (`.docx`, `.pptx`, `.xlsx`, `.odt`, `.odp`, `.ods`, `.odg`, `.epub`, `.sxw`, `.sxi`, `.sxc`, `.sxd`), optional LibreOffice-supported legacy documents (`.doc`, `.ppt`, `.xls`, `.rtf`, `.wpd`, `.pub`, `.vsd`, `.vsdx`, `.pages`, `.key`, `.numbers`, `.cdr`, `.abw`), and archives (`.zip`, `.cbz`, `.tar`, `.tar.gz`/`.tgz`, `.tar.bz2`, `.tar.xz`, `.tar.zst`, `.7z`, `.cbt`) as virtual folders across Hierarchical Treemap, Flat Treemap, Justified Grid, SIFT similarity search, deduplication, and deep-zoom inspection.
  - Color-coded hierarchy headers with crisp pill badges (`DIR`, `PDF`, `DJVU`, `DOCX`/`ODT`/`DOC`/`PPT`/`XLS`/`RTF`, `ZIP`/`TAR.GZ`/`7Z`) distinguish container types at a glance, while preserving nested subfolder trees inside archives.
  - Built-in MIT C++17 PDF XObject reader (`DCTDecode`, `FlateDecode` incl. >128 MB direct streaming, `LZWDecode`, `CCITTFaxDecode` via `libtiff`, vendored BSD-3-Clause `JBIG2Decode`, `ASCIIHex`/`ASCII85`/`RunLength`, PNG/TIFF predictors, `/SMask` alpha compositing, stripped/tiled page mosaic reassembly, PDF 1.5+ xref/object streams, >2 GiB wrapped-xref recovery, empty-password permissions-only RC4/AES-128/AES-256 decryption, and optional BSD-2-Clause `libopenjp2` for `JPXDecode`), built-in MIT C++17 DjVu decoder (`third_party/djvu/`, translated from `matyushkin/djvu-rs`: ZP, BZZ, IFF85, IW44, JB2, FGbz, bundled & indirect `DJVM`), built-in MIT random-access ZIP/ZIP64 reader over `zlib`, optional BSD-2-Clause `libarchive` with single-pass bounded extraction caching for sequential compressed archives, and an optional isolated persistent LibreOfficeKit helper (`picexplore-lok-helper`, dynamically loading system LibreOffice via MPL-2.0 headers with automatic idle shutdown and crash isolation) — keeping PicExplore strictly free of GPL/AGPL dependencies (optional `libheif` is LGPL and strictly dynamically linked only, opt-out via `-DPICEXPLORE_ENABLE_LIBHEIF=OFF`).
  - Prioritizes uncompressed images first, documents (PDFs, Office/EPUB ZIPs, then legacy LibreOffice docs) second, and generic archives (`.zip`/`.cbz`, then sequential `.tar.*`/`.7z`) last in the background. Enabled by default with independent toggles in `View` (`Include Images Inside PDFs` / `Office Docs` / `Archives`) and CLI flags (`--no-pdfs`, `--no-office`, `--no-archives`, `--no-containers`).
  - Context menu actions for embedded container images include **Extract Image As...**, **Open Source PDF / Document / Archive**, and transparent temporary extraction for **Open in External Editor**; standalone files and embedded copies deduplicate byte-for-byte via XXH3-128 hashing.
- **High-Performance LMDB Database**: Fast embedded LMDB storage (schema v4 with dedicated named sub-databases including PDF, DjVu, and archive container index caches plus indirect DjVu sibling deduplication) caches paths, hashes, versioned metadata, aspect-ratio thumbnails, pre-cropped square thumbnails (`sq128`, `sq64`), and resolution-tagged SIFT descriptor vectors with lock-free parallel read concurrency across all CPU cores.
- **Optional ICC Color Management**: When built with MIT-licensed Little CMS 2 (`lcms2`), automatically converts embedded ICC RGB and CMYK profiles (JPEG `APP2`, PNG `iCCP`, TIFF `ICCPROFILE`, WebP `ICCP`, AVIF, JPEG XL) to sRGB across both overview decoding and gigapixel tile pyramid streaming using a lock-free thread-local transform cache.
- **Cross-Platform Live Directory Watching**: Automatically detects added, deleted, or modified files in real time (`inotify` on Linux, `FSEvents` on macOS, `ReadDirectoryChangesW` on Windows).
- **Metadata & EXIF Inspector**: Collapsible info panel displaying image dimensions, file size, timestamps, asynchronous background-loaded EXIF metadata, duplicate occurrences, customizable font sizes (11pt to 24pt, or custom), and clickable folder breadcrumbs for directory filtering.
- **Comprehensive PDF Export**: Interactive dialog (<kbd>Ctrl+E</kbd>) and CLI exporter supporting Justified Grid, Flat Treemap, and Hierarchical Treemap layouts across diverse paper sizes (Letter, Legal, Tabloid, A4–A1), orientations, margins, print DPIs, and configurable compression (`DCTDecode`/JPEG by default for compact files, or lossless `FlateDecode`).

---

## GUI Controls & Navigation

| Action | Control | Description |
| :--- | :--- | :--- |
| **Switch to Justified Grid** | `Ctrl` + `1` | Switch to row-based justified photo gallery |
| **Switch to Flat Treemap** | `Ctrl` + `2` | Switch to flat squarified treemap collection view |
| **Switch to Hierarchical Treemap** | `Ctrl` + `3` | Switch to nested directory hierarchy treemap view |
| **Open Directory** | `Ctrl` + `O` | Open file chooser dialog to browse a new directory |
| **Search / Filter Gallery** | `Ctrl` + `F` | Focus toolbar search box (`Escape` clears active search/filter) |
| **Export as PDF** | `Ctrl` + `E` | Open interactive PDF export dialog |
| **Rescan & Retry** | `F5` | Rescan directory, check timestamps, and reload missing tiles |
| **Exit Application** | `Ctrl` + `Q` | Quit PicExplore |
| **Drill Down into Directory** | `Left Click` on folder header | Zoom into specific subdirectory in Hierarchical Treemap |
| **Navigate to Parent Directory** | `Left Click` on top parent bar | Zoom out to parent directory (`Ctrl` + `R` resets to root) |
| **Scroll Gallery** | `Mouse Wheel` / `Scrollbar` | Smooth vertical scrolling through image rows (Grid mode) |
| **Zoom Gallery Rows** | `Ctrl` + `Mouse Wheel` / `Ctrl` + `+` / `-` | Adjust row heights in Grid mode (`Ctrl` + `0` resets zoom) |
| **Select / Multi-Select** | `Left Click` / `Ctrl+Click` / `Shift+Click` / `Ctrl+A` | Select single, toggle, range-select, or select all visible images (`Ctrl+C` copies paths) |
| **Gallery Keyboard Nav** | `Arrows` / `Home` / `End` / `Enter` or `Space` | Navigate grid/treemap items (`Shift+Arrows` extends selection; `Enter`/`Space` opens viewer) |
| **Context Menu** | `Right Click` on image | Open menu: Show in Info Panel, External Editor, or Sort by SIFT Similarity |
| **Open Full-Res View** | `Double Click` / `Enter` / `Space` | Enter single-image deep zoom inspection mode |
| **Animated GIF / WebP** | `Space` / `,` / `.` | Play/pause animation (`Space`) or step previous/next frame (`,` / `.`) in single-image view |
| **Zoom in Full View** | `Mouse Wheel` | Zoom in/out at mouse cursor position |
| **Pan in Full View** | `Left Click + Drag` | Pan across zoomed image (or drag viewport box on minimap) |
| **Previous / Next Image** | `Left Arrow` / `Right Arrow` | Navigate adjacent images in single-image mode |
| **Exit Full View** | `Escape` | Return to gallery or treemap view |
| **Filter by Directory** | Click breadcrumb button | Filters current view to clicked folder (`Ctrl` + `R` resets filter) |
| **Toggle Info Panel** | `View` &rarr; `Information Panel` | Show/hide image details, EXIF, and duplicate list |
| **Toggle Minimap** | `View` &rarr; `Navigator (Minimap)` | Show/hide navigation minimap in full-res view |

---

## CLI Reference

```
Usage:
  picexplore [directory|files|globs...] [OPTIONS]

Positional Arguments:
  inputs                       Directories, image files, PDF documents, or glob patterns to explore

Options:
  -h, --help                   Print usage and options
  -d, --directory PATH         Directory of images to view or scan
  -g, --glob PATTERN           Glob pattern(s) of image files to view or scan
  -n, --no-recurse             Do not recurse into subdirectories
  --no-pdfs                    Do not extract or display images embedded inside PDF documents
  --no-office                  Do not extract or display images inside Office/EPUB documents
  --no-archives                Do not extract or display images inside archive files
  --no-containers              Disable scanning inside all container files (PDFs, Office docs, archives)
  -s, --scan                   Run batch scanner headlessly without launching GUI
  --pdf PATH                   Generate PDF gallery from database headlessly
  --db, --database PATH        Path to LMDB database file (default: ~/.cache/picexplore/cache.db)
  -l, --layout NAME            PDF Layout: justified, treemap, hierarchical-treemap (default: justified)
  -m, --metric NAME            Treemap Metric: file-size, pixel-area, duplicate-count, equal-size (default: file-size)
  --style NAME                 Treemap Render Style: thumbnails, cushion, file-type-colors (default: thumbnails)
  --paper-size NAME            Paper Size: letter, legal, tabloid, a4, a3, a2, a1 (default: letter)
  --orientation NAME           Page Orientation: portrait, landscape (default: portrait)
  --page-margin INCHES         Page margin in inches (default: 0.5)
  --dpi N                      Print resolution DPI (default: 300)
  --compression NAME           PDF image compression: jpeg (DCTDecode, default), flate (lossless)
  --deduplicate                Deduplicate identical images in flat PDF layouts
  --no-container-labels        Disable container banners/borders in hierarchical treemap
  --root-dir PATH              Root directory for hierarchical treemap
  --row-height N               Target row height in pixels for justified PDF layout (default: 150)
  --margin N                   Spacing between images in pixels for PDF (default: 10)
  --layout-pad N               Layout padding for all sides in pixels (default: 0)
  --layout-pad-top N           Layout padding top in pixels
  --layout-pad-bottom N        Layout padding bottom in pixels
  --layout-pad-left N          Layout padding left in pixels
  --layout-pad-right N         Layout padding right in pixels
  --cache-info                 Display LMDB cache and tile cache disk usage statistics
  --prune-cache                Garbage-collect stale LMDB entries and enforce tile cache disk quota
  --clear-tiles                Remove all cached tile pyramids from disk
  -v, --verbose                Enable verbose output and performance metrics
```

---

## Supported Image Formats

| Format | Extension | Decoding Pipeline |
| :--- | :--- | :--- |
| **JPEG** | `.jpg`, `.jpeg` | `libjpeg-turbo` with DCT-domain downscaling, streaming tiling, and TinyEXIF orientation |
| **PNG** | `.png` | Native `libpng` decoder with row-streaming downscaling and tiling |
| **WebP** | `.webp` | Native `libwebp` + optional `libwebpdemux` (animated WebP first frame), banded tiling |
| **TIFF (Single & Multi-Page)** | `.tif`, `.tiff` | `libtiff` with streaming strip/tile/scanline downscaling, multi-page IFD expansion (skipping reduced-res pyramids), ICC color management, and tiling |
| **Camera RAW (Previews)** | `.dng`, `.cr2`, `.cr3`, `.nef`, `.arw`, `.orf`, `.rw2`, `.pef`, `.srw`, `.raf` | Zero-dependency TIFF/IFD, Fuji RAF, and Canon CR3 embedded JPEG preview extractor with EXIF orientation and DCT-scaled `libjpeg-turbo` decoding |
| **SVG** | `.svg` | Vendored zlib-licensed NanoSVG (`third_party/nanosvg/`) vector probing and scaled RGB rasterization |
| **JPEG 2000 (Optional)** | `.jp2`, `.j2k`, `.j2c`, `.jpx` | `libopenjp2` (BSD-2-Clause) with wavelet `cp_reduce` downscaling and banded tiling |
| **AVIF (Optional)** | `.avif` | `libavif` (BSD-2-Clause) with `irot`/`imir` transform handling and ICC color management |
| **JPEG XL (Optional)** | `.jxl` | `libjxl` (BSD-3-Clause) with automatic orientation and ICC color management |
| **HEIF / HEIC (Optional)** | `.heic`, `.heif`, `.hif` | Dynamically linked shared `libheif` only (LGPL; disable with `-DPICEXPLORE_ENABLE_LIBHEIF=OFF`) |
| **BMP** | `.bmp` | Streaming uncompressed BMP decoder + `stb_image` fallback, banded tiling |
| **GIF / PNM / PSD / HDR / TGA** | `.gif`, `.ppm`, `.pgm`, `.pnm`, `.psd`, `.hdr`, `.tga` | Fast header probing + zero-dep `stb_image` decoding |
| **DjVu** | `.djvu`, `.djv` | Built-in pure C++17 MIT decoder (`third_party/djvu/`: IW44, JB2, BZZ, FGbz, bundled & indirect `DJVM`) with LMDB index caching and bounded-memory banded IW44 tile-pyramid streaming |
| **PDF (Embedded Images)** | `.pdf` | Built-in MIT PDF XObject reader (`DCTDecode`, `FlateDecode`, `LZWDecode`, `CCITTFaxDecode`, BSD `JBIG2Decode`, optional `JPXDecode`, strip/tile mosaic reassembly) with streaming row tiling |
| **Office / EPUB / OOo 1.x** | `.docx`, `.pptx`, `.xlsx`, `.odt`, `.odp`, `.ods`, `.odg`, `.epub`, `.sxw`, `.sxi`, `.sxc`, `.sxd` | Built-in MIT random-access ZIP/ZIP64 reader over `zlib` with native format decoders and tiling |
| **Legacy Office (Optional)** | `.doc`, `.ppt`, `.xls`, `.rtf`, `.wpd`, `.pub`, `.vsd`, `.pages`, `.key`, `.cdr`, `.abw`, ... | Optional isolated persistent `picexplore-lok-helper` (runtime `dlopen` of system LibreOfficeKit) converting to cached ODF ZIP |
| **Archives** | `.zip`, `.cbz`, `.tar`, `.tar.gz`/`.tgz`, `.tar.bz2`, `.tar.xz`, `.tar.zst`, `.7z`, `.cbt` | Built-in MIT ZIP reader + optional BSD `libarchive` with single-pass bounded extraction cache |

---

## Performance & Architecture

- **Unified User Content Cache (`~/.cache/picexplore/cache.db`)**: Global content-addressable LMDB database caches metadata, multi-scale thumbnails, and SIFT vectors across all viewed folders. Opening subdirectories and subsequently opening parent directories instantly reuses cached thumbnails with zero re-decoding.
- **Embedded SIFT Visual Search Engine**: Self-contained C++ implementation (derived from VLFeat) extracting 64-D global embeddings and 128-D Root-SIFT keypoint descriptors directly from aspect-ratio thumbnails without requiring external computer vision frameworks.
- **Squarified Treemap Layout Engine**: Zero-allocation C++17 algorithm utilizing sorted area index bounds and constant-time ratio evaluation to lay out 10,000+ images in under 1 millisecond.
- **Lock-Free Multi-Core LMDB Reads & Batched Writes**: Employs thread-local read-only transactions (`MDB_RDONLY`) without mutex locks so all CPU cores decode in parallel, paired with a dedicated batched thumbnail writer thread and a bounded LRU parsed-PDF index cache to avoid repeated xref parsing and per-thumbnail fsync stalls.
- **DCT-Domain JPEG Decoding**: Uses `libjpeg-turbo`'s IDCT scaling factors (1/1, 1/2, 1/4, 1/8) to decode JPEGs directly at requested thumbnail resolutions, saving significant CPU time and memory bandwidth.
- **Dedicated Square Thumbnail Cache**: Automatically generates and stores center-cropped square thumbnails (`hash:sq128`, `hash:sq64`) in LMDB for instant treemap mosaic rendering.
- **$O(1)$ LRU Memory Management**: Visibility and memory eviction use constant-time hash set checks and incremental size tracking, eliminating UI thread latency spikes.
- **Rotational HDD & Slow-I/O Optimization**: Detects rotational block devices (`/sys/block/*/queue/rotational`), serializes disk reads per physical device while keeping CPU decoding parallel across cores, sorts scan batches in elevator/inode order, hints `POSIX_FADV_SEQUENTIAL`, and uses stat-first progressive discovery so large HDD collections display immediately.
- **Priority Queue & Scroll Stabilization**: Prioritizes thumbnail generation for items currently visible in the viewport, waiting 500ms after scrolling stops to prevent pipeline thrashing.

---

## Building

### Prerequisites

Ensure you have CMake 3.12+, a C++17 compiler, and the required development libraries installed:

**Ubuntu / Debian:**
```bash
sudo apt-get update
sudo apt-get install cmake build-essential pkg-config \
    libfltk1.3-dev libjpeg-turbo8-dev libpng-dev \
    libwebp-dev libtiff-dev zlib1g-dev libopenjp2-7-dev \
    libavif-dev libjxl-dev libheif-dev liblcms2-dev libarchive-dev libreofficekit-dev
```
*(Note: `libopenjp2-7-dev`, `libavif-dev`, `libjxl-dev`, `libheif-dev`, `liblcms2-dev`, `libarchive-dev`, and `libreofficekit-dev` are all optional — `libheif` is linked strictly as a shared library and can be opted out via `-DPICEXPLORE_ENABLE_LIBHEIF=OFF`; LibreOfficeKit can be disabled via `-DPICEXPLORE_ENABLE_LIBREOFFICE=OFF`.)*

**Fedora / RHEL:**
```bash
sudo dnf install cmake gcc-c++ pkgconf-pkg-config \
    fltk-devel libjpeg-turbo-devel libpng-devel \
    libwebp-devel libtiff-devel zlib-devel openjpeg2-devel
```

**Arch Linux:**
```bash
sudo pacman -S cmake base-devel pkgconf fltk libjpeg-turbo libpng libwebp libtiff zlib openjpeg2
```

**macOS (Homebrew):**
```bash
brew install cmake pkg-config fltk jpeg-turbo libpng webp libtiff openjpeg libavif jpeg-xl little-cms2 libarchive
export PKG_CONFIG_PATH="$(brew --prefix)/lib/pkgconfig:$(brew --prefix jpeg-turbo)/lib/pkgconfig:$(brew --prefix libarchive)/lib/pkgconfig:$PKG_CONFIG_PATH"
```

**Windows (MSVC + vcpkg):**
```powershell
vcpkg install --triplet x64-windows fltk libjpeg-turbo libpng libwebp tiff zlib openjpeg lcms
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows
cmake --build build --config Release --parallel
```

### Build Steps

1. Clone the repository and submodules:
```bash
git clone --recursive https://github.com/starseeker/picexplore.git
cd picexplore
```
*(If already cloned without `--recursive`, run `git submodule update --init --recursive`)*

2. Build with CMake:
```bash
mkdir build && cd build
cmake ..
cmake --build . -j$(nproc)
```

The resulting executable `picexplore` will be in `build/`.

---

## License

PicExplore is open source under the [MIT License](LICENSE).

---

## AI

I have attempted to create PicExplore a number of times over the years, with
varying degrees of success.  I started back in the day with an attempt at a
manual translation of the justified layout algorithm to C, and earlier AIs in
GitHub Copilot were able to finish/correct that and handle the command line PDF
mode.  The GUI, however, proved less tractable—I had some notions of what
architecture I wanted (LMDB, concurrentqueue for async work, FLTK for
minimalist portability, fast libjpeg thumbnail decoding), but early attempts at
using AIs to realize it weren't successful.

This effort initially succeeded by leveraging Gemini 3.1 Pro High, replaced by
Gemini 3.7 Flash High when it became available, working through iterative
testing on my part to identify bottlenecks.  More recently, Gemini 3.8 Flash
and Gemini 4 Argon have been used to tackle to continue refining the design and
implementation.
