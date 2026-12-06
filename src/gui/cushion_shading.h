#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace cushion_shading {

// Shared Lambertian diffuse shading on accumulated parabolic cushion surfaces
// (van Wijk & van de Wetering), used identically by VirtualViewport and PDFGenerator.
inline constexpr double LIGHT_X = -0.436739;
inline constexpr double LIGHT_Y = -0.436739;
inline constexpr double LIGHT_Z =  0.786130;
inline constexpr double AMBIENT =  0.20;
inline constexpr double DIFFUSE =  0.80;

inline void ensure_default_surface(double layout_x, double layout_y,
                                   double layout_w, double layout_h,
                                   double& ax, double& bx, double& ay, double& by) {
    if (ax == 0.0 && ay == 0.0 && layout_w > 0.0 && layout_h > 0.0) {
        constexpr double h_val = 0.5;
        ax = -8.0 * h_val / (layout_w * layout_w);
        bx =  4.0 * h_val * (2.0 * layout_x + layout_w) / (layout_w * layout_w);
        ay = -8.0 * h_val / (layout_h * layout_h);
        by =  4.0 * h_val * (2.0 * layout_y + layout_h) / (layout_h * layout_h);
    }
}

// Renders a shaded RGB cushion into a clipped rectangle [x, y, w, h] inside a
// target RGB buffer of size (buf_w x buf_h), mapping pixel coordinates onto
// layout rectangle [layout_x, layout_y, layout_w, layout_h].
inline void render_rect(uint8_t* buffer, int buf_w, int buf_h,
                        int x, int y, int w, int h,
                        double layout_x, double layout_y,
                        double layout_w, double layout_h,
                        double ax, double bx, double ay, double by,
                        uint8_t base_r, uint8_t base_g, uint8_t base_b,
                        std::vector<double>& nx_buf,
                        std::vector<double>& ny_buf) {
    if (!buffer || buf_w <= 0 || buf_h <= 0 || w <= 0 || h <= 0 ||
        layout_w <= 0.0 || layout_h <= 0.0) {
        return;
    }

    ensure_default_surface(layout_x, layout_y, layout_w, layout_h, ax, bx, ay, by);

    const int x1 = std::clamp(x, 0, buf_w);
    const int y1 = std::clamp(y, 0, buf_h);
    const int x2 = std::clamp(x + w, 0, buf_w);
    const int y2 = std::clamp(y + h, 0, buf_h);
    if (x2 <= x1 || y2 <= y1) return;

    const double sx = layout_w / static_cast<double>(w);
    const double sy = layout_h / static_cast<double>(h);
    const int span_x = x2 - x1;
    const int span_y = y2 - y1;

    nx_buf.resize(static_cast<size_t>(span_x));
    for (int i = 0; i < span_x; ++i) {
        const double px = layout_x + (static_cast<double>((x1 + i) - x) + 0.5) * sx;
        nx_buf[static_cast<size_t>(i)] = ax * px + bx;
    }

    ny_buf.resize(static_cast<size_t>(span_y));
    for (int j = 0; j < span_y; ++j) {
        const double py = layout_y + (static_cast<double>((y1 + j) - y) + 0.5) * sy;
        ny_buf[static_cast<size_t>(j)] = ay * py + by;
    }

    for (int j = 0; j < span_y; ++j) {
        const double ny = ny_buf[static_cast<size_t>(j)];
        const double ny_term = -ny * LIGHT_Y + LIGHT_Z;
        const double ny2_plus1 = ny * ny + 1.0;
        uint8_t* ptr = buffer + (static_cast<size_t>(y1 + j) * buf_w + x1) * 3;

        for (int i = 0; i < span_x; ++i) {
            const double nx = nx_buf[static_cast<size_t>(i)];
            const double num = -nx * LIGHT_X + ny_term;
            const double den = std::sqrt(nx * nx + ny2_plus1);
            const double cos_theta = (num > 0.0) ? (num / den) : 0.0;
            const double intensity = AMBIENT + DIFFUSE * cos_theta;

            *ptr++ = static_cast<uint8_t>(std::clamp(base_r * intensity + 0.5, 0.0, 255.0));
            *ptr++ = static_cast<uint8_t>(std::clamp(base_g * intensity + 0.5, 0.0, 255.0));
            *ptr++ = static_cast<uint8_t>(std::clamp(base_b * intensity + 0.5, 0.0, 255.0));
        }
    }
}

} // namespace cushion_shading
