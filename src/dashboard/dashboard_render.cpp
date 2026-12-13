// SPDX-License-Identifier: BSD-3-Clause
// Layout and behaviour modelled on the November 2015 New Xbox One Experience
// (Home pivots, recent title with contextual items, Pins, Guide section rail,
// full-width dialogs). All shapes, colours, gamerpics and icons are drawn here or
// come from installed host fonts. No Microsoft image assets.
#include "dashboard_render.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

namespace xboxone::dashboard {
namespace {
constexpr std::uint32_t accent = 0xFF107C10;
constexpr std::uint32_t white = 0xFFFFFF, secondary = 0xB4B4B4, dim = 0x8A8A8A;
constexpr std::uint32_t avatar_colors[12] = {0xFF107C10, 0xFF0078D7, 0xFFE81123, 0xFF8764B8, 0xFFFF8C00, 0xFF00B7C3,
                                             0xFFC239B3, 0xFF498205, 0xFFCA5010, 0xFF6B69D6, 0xFF2D7D9A, 0xFF7A7574};

std::uint8_t channel(std::uint32_t c, int shift) { return static_cast<std::uint8_t>((c >> shift) & 0xFF); }

std::string clock_text() {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char text[8];
    std::snprintf(text, sizeof text, "%02d:%02d", local.tm_hour, local.tm_min);
    return text;
}

std::size_t utf8_count(const std::string& t) {
    return static_cast<std::size_t>(std::count_if(t.begin(), t.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
}

std::string glyph_utf8(char32_t cp) {
    return {static_cast<char>(0xE0 | (cp >> 12)), static_cast<char>(0x80 | ((cp >> 6) & 0x3F)), static_cast<char>(0x80 | (cp & 0x3F))};
}

// Darker shade of a colour, for the hero backdrop and the contextual square.
std::uint32_t shade(std::uint32_t c) { return 0xFF000000u | ((c & 0xFEFEFE) >> 1); }

std::uint32_t title_color_of(const std::string& hex, std::uint32_t fallback) {
    if (hex.size() != 7 || hex[0] != '#') return fallback;
    char* end = nullptr;
    const auto rgb = std::strtoul(hex.c_str() + 1, &end, 16);
    return end && !*end ? 0xFF000000u | static_cast<std::uint32_t>(rgb) : fallback;
}

float approach(float value, float target, double seconds, float rate) {
    const float k = 1.0f - static_cast<float>(std::exp(-rate * seconds));
    const float next = value + (target - value) * k;
    return std::fabs(next - target) < 0.25f ? target : next;
}

float ease(float t) { t = std::clamp(t, 0.0f, 1.0f); return 1 - (1 - t) * (1 - t) * (1 - t); }
} // namespace

void Canvas::blend(int x, int y, std::uint32_t argb, float coverage) {
    if (x < 0 || y < 0 || x >= w_ || y >= h_) return;
    const float a = (channel(argb, 24) / 255.0f) * coverage;
    if (a <= 0) return;
    auto& d = px_[static_cast<std::size_t>(y) * stride_ + x];
    const auto mix = [&](int shift) {
        return static_cast<std::uint32_t>(channel(argb, shift) * a + channel(d, shift) * (1 - a) + 0.5f) << shift;
    };
    const auto alpha = static_cast<std::uint32_t>(255 * a + channel(d, 24) * (1 - a) + 0.5f);
    d = (alpha << 24) | mix(16) | mix(8) | mix(0);
}

void Canvas::fill(int x, int y, int w, int h, std::uint32_t argb) {
    const int x0 = std::max(0, x), y0 = std::max(0, y), x1 = std::min(w_, x + w), y1 = std::min(h_, y + h);
    if (x0 >= x1 || y0 >= y1) return;
    if (channel(argb, 24) == 255) {
        for (int j = y0; j < y1; ++j) std::fill(px_ + static_cast<std::size_t>(j) * stride_ + x0, px_ + static_cast<std::size_t>(j) * stride_ + x1, argb);
        return;
    }
    for (int j = y0; j < y1; ++j) for (int i = x0; i < x1; ++i) blend(i, j, argb, 1);
}

void Canvas::gradient(int x, int y, int w, int h, std::uint32_t top, std::uint32_t bottom) {
    for (int j = 0; j < h; ++j) {
        const float t = h > 1 ? static_cast<float>(j) / (h - 1) : 0;
        std::uint32_t c = 0;
        for (int shift : {24, 16, 8, 0})
            c |= static_cast<std::uint32_t>(channel(top, shift) + (channel(bottom, shift) - channel(top, shift)) * t + 0.5f) << shift;
        fill(x, y + j, w, 1, c);
    }
}

void Canvas::border(int x, int y, int w, int h, int t, std::uint32_t argb) {
    fill(x, y, w, t, argb); fill(x, y + h - t, w, t, argb);
    fill(x, y + t, t, h - 2 * t, argb); fill(x + w - t, y + t, t, h - 2 * t, argb);
}

void Canvas::circle(float cx, float cy, float r, std::uint32_t argb) {
    for (int j = static_cast<int>(cy - r - 1); j <= static_cast<int>(cy + r + 1); ++j)
        for (int i = static_cast<int>(cx - r - 1); i <= static_cast<int>(cx + r + 1); ++i) {
            const float d = std::hypot(i + 0.5f - cx, j + 0.5f - cy);
            blend(i, j, argb, std::clamp(r - d + 0.5f, 0.0f, 1.0f));
        }
}

void Canvas::ring(float cx, float cy, float r, float t, std::uint32_t argb) {
    for (int j = static_cast<int>(cy - r - 1); j <= static_cast<int>(cy + r + 1); ++j)
        for (int i = static_cast<int>(cx - r - 1); i <= static_cast<int>(cx + r + 1); ++i) {
            const float d = std::hypot(i + 0.5f - cx, j + 0.5f - cy);
            blend(i, j, argb, std::clamp(std::min(r - d, d - (r - t)) + 0.5f, 0.0f, 1.0f));
        }
}

void Canvas::image(const Image& img, int x, int y, int w, int h, float opacity) {
    if (img.width <= 0 || img.height <= 0 || w <= 0 || h <= 0) return;
    const int x0 = std::max(0, x), y0 = std::max(0, y), x1 = std::min(w_, x + w), y1 = std::min(h_, y + h);
    for (int j = y0; j < y1; ++j) {
        const float v = ((j - y) + 0.5f) * img.height / h - 0.5f;
        const int v0 = std::clamp(static_cast<int>(std::floor(v)), 0, img.height - 1), v1 = std::min(v0 + 1, img.height - 1);
        const float fv = std::clamp(v - v0, 0.0f, 1.0f);
        for (int i = x0; i < x1; ++i) {
            const float u = ((i - x) + 0.5f) * img.width / w - 0.5f;
            const int u0 = std::clamp(static_cast<int>(std::floor(u)), 0, img.width - 1), u1 = std::min(u0 + 1, img.width - 1);
            const float fu = std::clamp(u - u0, 0.0f, 1.0f);
            const auto at = [&](int uu, int vv) { return img.pixels[static_cast<std::size_t>(vv) * img.width + uu]; };
            float c[4];
            for (int k = 0; k < 4; ++k) {
                const int shift = 24 - k * 8;
                const float top = channel(at(u0, v0), shift) * (1 - fu) + channel(at(u1, v0), shift) * fu;
                const float low = channel(at(u0, v1), shift) * (1 - fu) + channel(at(u1, v1), shift) * fu;
                c[k] = (top * (1 - fv) + low * fv) * opacity;
            }
            const float a = c[0] / 255.0f;
            if (a <= 0.001f) continue;
            auto& d = px_[static_cast<std::size_t>(j) * stride_ + i];
            const auto mix = [&](int k, int shift) {
                return static_cast<std::uint32_t>(std::clamp(c[k] + channel(d, shift) * (1 - a), 0.0f, 255.0f)) << shift;
            };
            d = 0xFF000000u | mix(1, 16) | mix(2, 8) | mix(3, 0);
        }
    }
}

bool Renderer::draw(const Dashboard& ui, Canvas& canvas, Resources& res, double seconds, bool overlay) {
    clock_ += seconds;
    const float s = std::min(canvas.width() / 1920.0f, canvas.height() / 1080.0f);
    const float ox = (canvas.width() - 1920 * s) / 2, oy = (canvas.height() - 1080 * s) / 2;
    const auto X = [&](float v) { return static_cast<int>(std::lround(ox + v * s)); };
    const auto Y = [&](float v) { return static_cast<int>(std::lround(oy + v * s)); };
    const auto S = [&](float v) { return std::max(1, static_cast<int>(std::lround(v * s))); };
    const auto text = [&](const std::string& t, float x, float y, float w, float h, float size, Font f, std::uint32_t rgb,
                          Align a = Align::left) { res.text(canvas, t, X(x), Y(y), S(w), S(h), S(size), f, rgb, a); };
    const auto fill = [&](float x, float y, float w, float h, std::uint32_t c) { canvas.fill(X(x), Y(y), S(w), S(h), c); };
    // Word-wrapped paragraph; widths are estimated from the font size (no measuring API on Resources).
    const auto paragraph = [&](const std::string& t, float x, float y, float w, float size, std::uint32_t rgb, Align a = Align::left) {
        const auto per_line = std::max<std::size_t>(8, static_cast<std::size_t>(w / (size * 0.5f)));
        std::string line, word;
        float ly = y;
        const auto flush = [&] { if (!line.empty()) { text(line, x, ly, w, size * 1.5f, size, Font::regular, rgb, a); ly += size * 1.5f; line.clear(); } };
        for (std::size_t i = 0; i <= t.size(); ++i) {
            if (i < t.size() && t[i] != ' ') { word += t[i]; continue; }
            if (!line.empty() && utf8_count(line) + 1 + utf8_count(word) > per_line) flush();
            line += (line.empty() ? "" : " ") + word;
            word.clear();
        }
        flush();
        return ly;
    };
    // Independent gamerpic: a flat colour square with a head-and-shoulders silhouette.
    const auto gamerpic = [&](float x, float y, float size, std::uint32_t index) {
        const std::uint32_t c = avatar_colors[index % 12];
        fill(x, y, size, size, c);
        const std::uint32_t light = 0xFF000000u | (((c & 0xFEFEFE) >> 1) + 0x7F7F7F) ;
        canvas.circle(ox + (x + size / 2) * s, oy + (y + size * 0.40f) * s, size * 0.17f * s, light);
        const float cx = x + size / 2, cy = y + size * 1.02f, rx = size * 0.34f, ry = size * 0.33f;
        for (int row = Y(cy - ry); row < Y(y + size); ++row) {
            const float dy = ((row - oy) / s - cy) / ry;
            if (std::fabs(dy) >= 1) continue;
            const float half = rx * std::sqrt(1 - dy * dy);
            canvas.fill(X(cx - half), row, X(cx + half) - X(cx - half), 1, light);
        }
    };

    // Animation targets.
    if (ui.page != last_page_ || ui.home_tab != last_tab_) { page_ = 0; last_page_ = ui.page; last_tab_ = ui.home_tab; focus_valid_ = false; }
    page_ = std::min(1.0f, page_ + static_cast<float>(seconds / 0.25));
    guide_ = std::clamp(guide_ + static_cast<float>(seconds / 0.2) * (ui.guide_open ? 1 : -1), 0.0f, 1.0f);
    dialog_ = std::clamp(dialog_ + static_cast<float>(seconds / 0.15) * (ui.dialogs.empty() ? -1 : 1), 0.0f, 1.0f);
    scroll_ = approach(scroll_, static_cast<float>(ui.scroll), seconds, 14);
    const float slide = (1 - ease(page_)) * 40;

    const Item* focus = nullptr;
    auto items = ui.items();
    const float shift = -scroll_ + slide;
    const bool title_surface = ui.page == Page::session;
    if (overlay || title_surface) {
        for (int y = 0; y < canvas.height(); ++y)
            std::fill_n(canvas.pixels() + std::size_t(y) * canvas.stride(), canvas.width(), overlay ? 0u : 0xFF000000u);
    }
    const auto* p = ui.profile();
    if (!overlay && !title_surface) {
    canvas.gradient(0, 0, canvas.width(), canvas.height(), 0xFF1A1A1A, 0xFF0B0B0B);

    // Top bar. Home: gamer top left, small pivots near the centre, clock top right (all scroll with the page).
    // Other pages: page title on the left, gamer and clock on the right.
    const float bar = ui.page == Page::home ? -scroll_ : 0.0f;
    text(clock_text(), 1700, 40 + bar, 124, 56, 24, Font::regular, white, Align::right);
    if (ui.page == Page::home) {
        if (p) {
            gamerpic(66, 36 + bar, 62, p->avatar);
            text(p->name, 148, 30 + bar, 460, 40, 24, Font::regular, white);
            text(ui.translate("Offline"), 148, 66 + bar, 460, 28, 16, Font::regular, secondary);
        }
        static constexpr const char* pivots[] = {"Home", "Community", "OneGuide", "Store"};
        float px = 640;
        for (int i = 0; i < 4; ++i) {
            const auto name = ui.translate(pivots[i]);
            const float w = 24.0f * 0.56f * static_cast<float>(utf8_count(name));
            text(name, px, 44 + bar, w + 20, 48, 24, i == ui.home_tab ? Font::semibold : Font::regular, i == ui.home_tab ? white : dim);
            px += w + 52;
        }
    } else {
        if (p && ui.page != Page::sign_in && ui.page != Page::keyboard) {
            gamerpic(1630, 40, 48, p->avatar);
            text(p->name, 1200, 36, 414, 56, 24, Font::regular, white, Align::right);
        }
        const auto heading = ui.header();
        const bool centred = ui.page == Page::sign_in || ui.page == Page::keyboard;
        if (!heading.empty())
            text(heading, centred ? 0.0f : 96.0f, (ui.page == Page::keyboard ? 170.0f : centred ? 230.0f : 36.0f) + slide,
                 centred ? 1920.0f : 1100.0f, 64, centred ? 52.0f : 38.0f, Font::light, white, centred ? Align::center : Align::left);
    }

    focus = ui.guide_open || !ui.dialogs.empty() ? nullptr : ui.focused(items);

    // Page decorations.
    if (ui.page == Page::home && ui.home_tab != 0) {
        static constexpr std::pair<const char*, const char*> offline[] = {{}, {"Community", "\xEE\x9C\x96"},
                                                                          {"OneGuide", "\xEE\x9F\xB4"}, {"Store", "\xEE\x9C\x99"}};
        const auto& [name, icon] = offline[ui.home_tab];
        text(icon, 0, 300 + slide, 1920, 120, 96, Font::icons, dim, Align::center);
        text(ui.translate(name) + " - " + ui.translate("Offline"), 0, 440 + slide, 1920, 64, 40, Font::light, white, Align::center);
        text(ui.translate("Xbox Live isn't available in this local dashboard."), 0, 512 + slide, 1920, 40, 24, Font::regular, secondary, Align::center);
        text(ui.translate("Nothing here is simulated: no friends, parties, messages, feeds or store."), 0, 556 + slide, 1920, 36, 20,
             Font::regular, dim, Align::center);
    } else if (ui.page == Page::home) {
        // Guide icons along the left edge, as the collapsed Guide shows them on Home (press left or the Xbox button).
        const auto& tabs = Dashboard::guide_tabs();
        for (std::size_t i = 1; i + 1 < tabs.size(); ++i)
            text(glyph_utf8(tabs[i].glyph), 72, 180 + static_cast<float>(i - 1) * 72 + shift, 64, 48, 24, Font::icons, dim, Align::center);
        int recent_y = 0, pin_y = 0;
        for (const auto& it : items) {
            if (it.kind == Kind::tile && !it.key.starts_with("pin:") && !recent_y) recent_y = it.rect.y;
            if ((it.key.starts_with("pin:") || it.key == "home:pins") && !pin_y) pin_y = it.rect.y;
        }
        if (recent_y) text(ui.translate("Recent"), 168, recent_y - 58 + shift, 600, 48, 30, Font::light, white);
        if (pin_y) text(ui.translate("Pins"), 168, pin_y - 58 + shift, 600, 48, 30, Font::light, white);
        // Tips tile beside the contextual row, in the accent colour; a real control hint, not focusable.
        if (!items.empty() && items.front().kind == Kind::hero) {
            fill(1444, 784 + shift, 380, 200, accent);
            text(glyph_utf8(0xE82F), 1464, 800 + shift, 48, 48, 28, Font::icons, white);
            text(ui.translate("Tip"), 1520, 800 + shift, 284, 48, 22, Font::semibold, white);
            paragraph(ui.translate("Press RT to jump to your Pins, then LT to come back."), 1464, 860 + shift, 340, 19, white);
        }
    } else if (ui.page == Page::library) {
        const auto count = std::count_if(items.begin(), items.end(), [](const Item& i) { return i.key.starts_with("title:"); });
        text(ui.translate(ui.library_category ? "Queue" : "Games") + "  " + std::to_string(count) + "   " +
             ui.translate(ui.library_by_name ? "Sort: A-Z" : "Sort: recent"), 520, 132 + slide, 1300, 48, 24, Font::regular, secondary);
        if (ui.library_category == 1 && !count) text(ui.translate("Nothing queued"), 520, 200 + slide, 1300, 48, 24, Font::regular, dim);
    } else if (ui.page == Page::details) {
        if (const auto* t = ui.title(ui.selected_title)) {
            fill(96, 150 + shift, 400, 400, title_color_of(t->background_color, 0xFF2B2B2B));
            if (const auto* img = res.image(t->logo)) canvas.image(*img, X(136), Y(190 + shift), S(320), S(320));
            else text("\xEE\x9F\xBC", 96, 150 + shift, 400, 400, 120, Font::icons, white, Align::center);
            text(t->name, 540, 136 + shift, 1300, 72, 48, Font::light, white);
            const char* readiness = t->readiness == console::Readiness::ready ? "Ready" :
                                    t->readiness == console::Readiness::blocked ? "Blocked" : "Not checked";
            char size[32];
            std::snprintf(size, sizeof size, "%.1f MB", static_cast<double>(t->executable_size) / (1024.0 * 1024.0));
            const std::pair<std::string, std::string> rows[] = {
                {ui.translate("Publisher"), t->publisher},
                {ui.translate("Version"), t->version},
                {ui.translate("Package"), t->package_name},
                {ui.translate("Executable"), t->executable},
                {ui.translate("Size"), size},
                {"SHA-256", t->id.substr(0, 16) + "..."},
                {ui.translate("Compatibility"), ui.translate(readiness) + (t->check_detail.empty() ? "" : " - " + t->check_detail)},
                {ui.translate("Last result"), t->last_result.empty() ? ui.translate("Never") : t->last_result},
                {ui.translate("Times played"), std::to_string(t->play_count)}};
            float y = 214;
            for (const auto& [label, value] : rows) {
                text(label, 540, y + shift, 260, 36, 21, Font::regular, dim);
                text(value, 800, y + shift, 1024, 36, 21, Font::regular, secondary);
                y += 38;
            }
        }
    } else if (ui.page == Page::keyboard) {
        fill(444, 290 + slide, 1032, 84, 0xFF2B2B2B);
        fill(444, 370 + slide, 1032, 4, accent);
        const bool caret = std::fmod(clock_, 1.0) < 0.55;
        text(ui.keyboard_text + (caret ? "|" : " "), 468, 290 + slide, 990, 84, 38, Font::regular, white);
    }

    // Animated focus box.
    if (focus) {
        const Box target{static_cast<float>(focus->rect.x), focus->rect.y + shift, static_cast<float>(focus->rect.w), static_cast<float>(focus->rect.h)};
        if (!focus_valid_ || last_focus_.empty()) focus_ = target;
        focus_.x = approach(focus_.x, target.x, seconds, 22); focus_.y = approach(focus_.y, target.y, seconds, 22);
        focus_.w = approach(focus_.w, target.w, seconds, 22); focus_.h = approach(focus_.h, target.h, seconds, 22);
        focus_valid_ = true;
        last_focus_ = focus->key;
    }
    const auto list_kind = [](Kind k) { return k == Kind::menu || k == Kind::option || k == Kind::button || k == Kind::key; };
    if (focus && list_kind(focus->kind)) fill(focus_.x, focus_.y, focus_.w, focus_.h, accent);

    for (const auto& it : items) {
        const bool focused = focus && &it == focus;
        const float x = static_cast<float>(it.rect.x), y = it.rect.y + shift, w = static_cast<float>(it.rect.w), h = static_cast<float>(it.rect.h);
        if (y + h < 0 || y > 1080) continue;
        switch (it.kind) {
        case Kind::action_tile: { // NXOE system tiles: dark translucent, white line icon
            fill(x, y, w, h, focused ? 0xFF3A3A3A : 0xFF262626);
            if (it.key == "home:ctx:manage") { // contextual row: title-coloured square, title name, action
                fill(x, y, h, h, shade(it.color));
                text(it.glyph, x, y, h, h, 56, Font::icons, white, Align::center);
                text(it.label, x + h + 28, y + 44, w - h - 56, 48, 30, Font::light, white);
                text(it.detail, x + h + 28, y + 100, w - h - 56, 36, 20, Font::regular, secondary);
            } else if (w >= 400) { // icon, action, context line
                text(it.glyph, x + 24, y, 64, h, 36, Font::icons, white, Align::center);
                text(it.label, x + 112, y + h / 2 - 44, w - 136, 44, 26, Font::regular, white);
                text(it.detail, x + 112, y + h / 2, w - 136, 40, 20, Font::regular, secondary);
            } else if (h >= 190) { // icon above, label strip along the bottom
                text(it.glyph, x, y, w, h - 64, 56, Font::icons, white, Align::center);
                fill(x, y + h - 64, w, 64, 0x66000000);
                text(it.label, x + 16, y + h - 64, w - 32, it.detail.empty() ? 64.0f : 38.0f, 19, Font::regular, white);
                if (!it.detail.empty()) text(it.detail, x + 16, y + h - 30, w - 32, 26, 16, Font::regular, secondary);
            } else {
                text(it.glyph, x + 16, y, 48, h, 26, Font::icons, white, Align::center);
                text(it.label, x + 76, y, w - 88, h, 21, Font::regular, white);
            }
            break;
        }
        case Kind::hero: case Kind::tile: {
            const bool hero = it.kind == Kind::hero;
            const std::uint32_t base = it.color == 0xFF2B2B2B ? 0xFF262626 : it.color;
            fill(x, y, w, h, hero ? shade(base) : base);
            const auto* img = it.image.empty() ? nullptr : res.image(it.image);
            const bool label = !hero && (!img || focused);
            const float label_h = 44.0f;
            if (img) {
                const float box = hero ? h * 0.6f : std::min(w, h) * 0.66f;
                canvas.image(*img, X(x + (w - box) / 2), Y(y + (h - box) / 2 - (hero ? 40 : 0)), S(box), S(box));
            } else {
                const auto icon = it.glyph.empty() ? std::string("\xEE\x9F\xBC") : it.glyph;
                text(icon, x, y, w, hero ? h - 120 : h - label_h / 2, hero ? 120.0f : 56.0f, Font::icons, 0xE6E6E6, Align::center);
            }
            if (hero) { // NXOE hero: the title's name on a banner in its own colour, bottom left
                fill(x, y + h - 112, 572, 112, base);
                text(it.detail, x + 28, y + h - 104, 516, 30, 18, Font::regular, secondary);
                text(it.label, x + 28, y + h - 76, 516, 60, 38, Font::light, white);
            } else if (label) {
                fill(x, y + h - label_h, w, label_h, 0x99000000);
                text(it.label, x + 12, y + h - label_h, w - 24, label_h, 18, Font::regular, white);
            }
            if (!it.value.empty() && it.kind == Kind::tile) {
                const std::uint32_t badge = it.value == ui.translate("Ready") ? 0xFF16C60C : it.value == ui.translate("Blocked") ? 0xFFFF8C00 : 0xFF6E6E6E;
                canvas.circle(ox + (x + w - 16) * s, oy + (y + 16) * s, 6 * s, badge);
            }
            if (it.selected) fill(x, y, w, 5, 0xFFFFFFFF);
            break;
        }
        case Kind::profile: {
            if (it.key == "profile:new") {
                fill(x + 20, y, 200, 200, focused ? 0xFF3A3A3A : 0xFF262626);
                text(it.glyph, x + 20, y, 200, 200, 56, Font::icons, white, Align::center);
            } else {
                gamerpic(x + 20, y, 200, static_cast<std::uint32_t>(std::stoul(it.value.empty() ? "0" : it.value)));
            }
            text(it.label, x, y + 212, w, 48, 24, Font::regular, focused ? white : secondary, Align::center);
            break;
        }
        case Kind::menu: case Kind::button: {
            if (!focused) fill(x, y, w, h, it.kind == Kind::button ? 0xFF2B2B2B : 0x00000000);
            if (it.selected && it.kind == Kind::menu) fill(x, y, 4, h, focused ? 0xFFFFFFFF : accent);
            float tx = x + 24;
            if (!it.glyph.empty()) { text(it.glyph, x + 20, y, 40, h, 22, Font::icons, white, Align::center); tx = x + 76; }
            text(it.label, tx, y, w - (tx - x) - 16, h, 23, Font::regular, white);
            break;
        }
        case Kind::option: {
            if (!it.heading.empty()) text(it.heading, x, y - 44, w, 40, 22, Font::semibold, secondary);
            if (!focused) fill(x, y, w, h, 0xFF1F1F1F);
            text(it.label, x + 24, y, w * 0.55f, h, 23, Font::regular, white);
            if (it.detail == "avatar") {
                const auto index = static_cast<std::uint32_t>(std::stoul(it.value.empty() ? "0" : it.value));
                gamerpic(x + w - 72, y + (h - 52) / 2, 52, index);
                if (focused) text("\xEE\x9D\xAC          \xEE\x9D\xAD", x + w - 240, y, 140, h, 16, Font::icons, white, Align::center);
            } else {
                const bool icon = it.value.size() == 3 && static_cast<unsigned char>(it.value[0]) == 0xEE;
                text(it.value, x + w * 0.45f, y, w * 0.55f - 24, h, icon ? 24.0f : 21.0f, icon ? Font::icons : Font::regular,
                     focused ? white : secondary, Align::right);
            }
            break;
        }
        case Kind::key: {
            if (!focused) fill(x, y, w, h, it.selected ? 0xFF4A4A4A : 0xFF333333);
            if (!it.glyph.empty()) {
                text(it.glyph, x + 12, y, 36, h, 20, Font::icons, white, Align::center);
                text(it.label, x + 48, y, w - 56, h, 20, Font::regular, white, Align::center);
            } else text(it.label, x, y, w, h, it.label.size() == 1 ? 32.0f : 22.0f, Font::regular, white, Align::center);
            break;
        }
        case Kind::field: break;
        }
        if (focused && !list_kind(it.kind)) { // NXOE focus: white outline hugging the tile
            const float grow = 4;
            const float fy = focus_.y - grow;
            const float fx = it.kind == Kind::profile ? focus_.x + 20 - grow : focus_.x - grow;
            const float fw = it.kind == Kind::profile ? 200 + grow * 2 : focus_.w + grow * 2;
            const float fh = it.kind == Kind::profile ? 200 + grow * 2 : focus_.h + grow * 2;
            canvas.border(X(fx), Y(fy), S(fw), S(fh), S(3), 0xFFFFFFFF);
        }
    }

    // Button hints.
    if (!ui.guide_open && ui.dialogs.empty()) {
        struct Hint { const char* pad; std::uint32_t color; const char* key; const char* label; };
        std::vector<Hint> hints{{"A", 0xFF16C60C, "Enter", "Select"}};
        if (ui.page != Page::home && ui.page != Page::sign_in) hints.push_back({"B", 0xFFE81123, "Esc", "Back"});
        if (focus && focus->manage) hints.push_back({"\xE2\x98\xB0", 0xFF555555, "F2", "Manage"});
        if (focus && focus->secondary) hints.push_back({"X", 0xFF0078D7, "Del", "Remove"});
        if (ui.page == Page::home && ui.home_tab == 0)
            hints.push_back({"RT", 0xFF555555, "]", "Pins"});
        if (ui.page == Page::keyboard) hints = {{"A", 0xFF16C60C, "A-Z", "Select"}, {"X", 0xFF0078D7, "Bksp", "Delete"},
                                                {"Y", 0xFFFFB900, "Space", "Space"}, {"\xE2\x98\xB0", 0xFF555555, "Enter", "Done"}};
        if (p) hints.push_back({"\xE2\x93\x8D", 0xFF107C10, "Home", "Guide"});
        fill(0, 1000, 1920, 80, 0xFF101010);
        float x = 1824;
        for (auto hint = hints.rbegin(); hint != hints.rend(); ++hint) {
            const auto label = ui.translate(hint->label);
            const float label_w = 22.0f + 11.0f * static_cast<float>(utf8_count(label));
            x -= label_w;
            text(label, x, 1020, label_w, 40, 20, Font::regular, secondary);
            if (ui.controller_hints) {
                x -= 40;
                canvas.circle(ox + (x + 16) * s, oy + 1040 * s, 15 * s, hint->color);
                text(hint->pad, x, 1020, 32, 40, std::strlen(hint->pad) > 1 && hint->pad[0] != '\xE2' ? 13.0f : 18.0f, Font::semibold, white, Align::center);
            } else {
                const float key_w = 16.0f + 10.0f * static_cast<float>(std::char_traits<char>::length(hint->key));
                x -= key_w + 8;
                canvas.border(X(x), Y(1024), S(key_w), S(32), S(2), 0xFF8A8A8A);
                text(hint->key, x, 1024, key_w, 32, 16, Font::regular, white, Align::center);
            }
            x -= 28;
        }
        text(ui.translate("Locally recreated dashboard. Not Xbox One SystemOS."), 96, 1020, 900, 40, 16, Font::regular, 0x6A6A6A);
    }

    }
    // Toasts: bottom-centre notification band, as Xbox One pops them.
    float ty = 900;
    for (auto toast = ui.toasts.rbegin(); (!title_surface || ui.guide_open) && toast != ui.toasts.rend(); ++toast) {
        const float in = std::clamp(static_cast<float>(5.0 - toast->remaining) / 0.25f, 0.0f, 1.0f);
        const float y = ty + (1 - ease(in)) * 60;
        fill(600, y, 720, 72, 0xF0202020);
        fill(600, y, 72, 72, accent);
        text(toast->glyph, 600, y, 72, 72, 26, Font::icons, white, Align::center);
        text(toast->text, 696, y, 600, 72, 21, Font::regular, white);
        ty -= 84;
    }

    // Guide: 600 px blade from the left edge; the section's pane on the left, the icon rail on its right edge.
    if (guide_ > 0) {
        const float g = ease(guide_);
        canvas.fill(0, 0, canvas.width(), canvas.height(), static_cast<std::uint32_t>(0x99 * g) << 24);
        const float left = -600 * (1 - g);
        canvas.fill(0, 0, X(left + 496), canvas.height(), 0xFF2B2B2B);
        canvas.fill(X(left + 496), 0, X(left + 600) - X(left + 496), canvas.height(), 0xFF1C1C1C);
        const auto& tabs = Dashboard::guide_tabs();
        const auto tab = static_cast<std::size_t>(std::clamp(ui.guide_tab, 0, static_cast<int>(tabs.size()) - 1));
        const float cx = left + 40, cw = 432;
        text(tab == 0 && p ? p->name : ui.translate(tabs[tab].name), cx, 40, cw, 56, 36, Font::light, white);
        if (p) text(tab == 0 ? ui.translate("Offline") : p->name, cx, 96, cw, 32, 20, Font::regular, secondary);
        const auto guide = ui.guide_items();
        const Item* gf = ui.dialogs.empty() ? ui.focused(guide) : nullptr;
        bool recent_heading = false;
        for (const auto& it : guide) {
            const float x = it.rect.x + left, y = static_cast<float>(it.rect.y), w = static_cast<float>(it.rect.w), h = static_cast<float>(it.rect.h);
            const bool rail = it.key.starts_with("guide:tab:");
            if (rail) {
                if (it.selected) fill(x, y, w, h, accent);
                if (it.kind == Kind::profile) gamerpic(x + 20, y + 20, 64, static_cast<std::uint32_t>(std::stoul(it.value)));
                else text(it.glyph, x, y, w, h, 30, Font::icons, it.selected || &it == gf ? white : secondary, Align::center);
                if (&it == gf) canvas.border(X(x), Y(y), S(w), S(h), S(3), 0xFFFFFFFF);
                continue;
            }
            if (&it == gf) fill(x, y, w, h, accent);
            if (it.key.starts_with("guide:recent:")) {
                if (!recent_heading) {
                    fill(x, y - 52, w, 40, 0xFF3A3A3A);
                    text(ui.translate("Recent"), x + 16, y - 52, w - 32, 40, 20, Font::regular, white);
                    recent_heading = true;
                }
                fill(x + 12, y + 10, 44, 44, it.color);
                if (const auto* img = it.image.empty() ? nullptr : res.image(it.image)) canvas.image(*img, X(x + 16), Y(y + 14), S(36), S(36));
                text(it.label, x + 72, y, w - 88, h, 22, Font::regular, white);
                continue;
            }
            text(it.glyph, x + 16, y, 40, h, 22, Font::icons, white, Align::center);
            text(it.label, x + 72, y, w - 88, h, 22, Font::regular, white);
        }
        if (tab == 0 && p) {
            gamerpic(cx, 160, 112, p->avatar);
            text(p->name, cx + 136, 172, cw - 136, 44, 28, Font::regular, white);
            text(ui.translate("Local profile") + "  " + p->id.substr(0, 8), cx + 136, 220, cw - 136, 32, 18, Font::regular, secondary);
        } else if (tabs[tab].online) {
            text(glyph_utf8(tabs[tab].glyph), cx, 260, cw, 120, 72, Font::icons, dim, Align::center);
            text(ui.translate("Offline"), cx, 400, cw, 48, 30, Font::light, white, Align::center);
            const float after = paragraph(ui.translate("Xbox Live isn't available in this local dashboard."), cx, 460, cw, 19, secondary, Align::center);
            paragraph(ui.translate("Nothing here is simulated: no friends, parties, messages, feeds or store."), cx, after + 12, cw, 17, dim, Align::center);
        } else if (tab == 5) {
            float y = 180;
            if (ui.notification_log.empty()) text(ui.translate("No notifications"), cx, y, cw, 48, 22, Font::regular, dim);
            for (const auto& n : ui.notification_log) {
                if (y > 960) break;
                fill(left + 24, y, 60, 60, accent);
                text("\xEE\xAA\x8F", left + 24, y, 60, 60, 22, Font::icons, white, Align::center);
                text(n, left + 100, y, 372, 60, 19, Font::regular, white);
                y += 84;
            }
        } else if (tab == 7) {
            text(glyph_utf8(tabs[tab].glyph), cx, 260, cw, 120, 72, Font::icons, dim, Align::center);
            paragraph(ui.translate("Snapping apps isn't available in this local dashboard."), cx, 400, cw, 20, secondary, Align::center);
        }
    }

    // Dialog: full-width band, as Xbox One system dialogs.
    if (!ui.dialogs.empty()) {
        const auto& d = ui.dialogs.back();
        const float a = ease(dialog_);
        canvas.fill(0, 0, canvas.width(), canvas.height(), static_cast<std::uint32_t>(0xB0 * a) << 24);
        const float line_h = d.monospace ? 30.0f : 40.0f;
        const float h = 220 + line_h * static_cast<float>(d.lines.size());
        const float y = (1080 - h) / 2 + (1 - a) * 30;
        canvas.fill(0, Y(y), canvas.width(), S(h), 0xFF262626);
        text(d.title, 360, y + 32, 1200, 56, 36, Font::light, white);
        float ly = y + 104;
        for (std::size_t i = 0; i < d.lines.size(); ++i) {
            const bool mono = d.monospace && i > 0;
            text(d.lines[i], 360, ly, 1200, line_h, mono ? 17.0f : 22.0f, mono ? Font::mono : Font::regular, i == 0 ? white : secondary);
            ly += line_h;
        }
        float bx = 360;
        for (std::size_t i = 0; i < d.buttons.size(); ++i) {
            fill(bx, y + h - 88, 300, 56, static_cast<int>(i) == d.focus ? accent : 0xFF3A3A3A);
            text(d.buttons[i], bx, y + h - 88, 300, 56, 22, Font::regular, white, Align::center);
            bx += 316;
        }
    }

    // Page transition fade.
    if (!overlay && !title_surface && page_ < 1) canvas.fill(0, 0, canvas.width(), canvas.height(), static_cast<std::uint32_t>(0xC0 * (1 - ease(page_))) << 24 | 0x0A0A0A);

    const bool focus_moving = focus && (std::fabs(focus_.x - focus->rect.x) > 0.3f || std::fabs(focus_.y - (focus->rect.y + shift)) > 0.3f ||
                                        std::fabs(focus_.w - focus->rect.w) > 0.3f || std::fabs(focus_.h - focus->rect.h) > 0.3f);
    return page_ < 1 || (guide_ > 0 && guide_ < 1) || (dialog_ > 0 && dialog_ < 1) || focus_moving ||
           std::fabs(scroll_ - ui.scroll) > 0.3f || !ui.toasts.empty() || ui.page == Page::keyboard;
}

} // namespace xboxone::dashboard
