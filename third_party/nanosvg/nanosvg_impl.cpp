/*
 * nanosvg_impl.cpp - Compilation unit for header-only NanoSVG (zlib license)
 */

#include <cmath>
#include <cstdio>
#include <cstring>

#if defined(_MSC_VER)
#  pragma warning(push)
#  pragma warning(disable: 4244 4267 4457 4458 4706 4996)
#endif
#define NANOSVG_ALL_COLOR_KEYWORDS
#define NANOSVG_IMPLEMENTATION
#include "nanosvg/nanosvg.h"

#define NANOSVGRAST_IMPLEMENTATION
#include "nanosvg/nanosvgrast.h"
#if defined(_MSC_VER)
#  pragma warning(pop)
#endif
