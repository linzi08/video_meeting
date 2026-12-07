// =============================================================================
// 会议画面布局算法 —— 实现
// =============================================================================
#include "layout.h"

#include <algorithm>

namespace vm::ui {

static void SpecToTile(const TileSpec& s, render::TileDraw* t, const RECT& rc) {
    t->rect       = rc;
    t->stream     = s.stream;
    t->videoOff   = s.videoOff || s.kind == TileSpec::Kind::Placeholder;
    t->paused     = s.paused;
    t->muted      = s.muted;
    t->speaking   = s.speaking;
    t->shareBadge = s.shareBadge;
    t->label      = s.label;
}

std::vector<render::TileDraw> ComputeLayout(const std::vector<TileSpec>& sideSpecs,
                                            const TileSpec* mainSpec, int clientW,
                                            int clientH, UINT dpi, int sidebarScroll) {
    auto S = [&](int dip) { return MulDiv(dip, (int)dpi, 96); };
    std::vector<render::TileDraw> out;

    // ---------- 共享模式：主区 + 右侧边栏 ----------
    if (mainSpec) {
        int gap      = S(6);
        int sidebarW = S(200);
        // 边栏没内容 → 主区铺满
        bool hasSide = !sideSpecs.empty();
        int  mainW   = hasSide ? clientW - sidebarW - gap : clientW;
        if (mainW > 0) {
            render::TileDraw t;
            SpecToTile(*mainSpec, &t, RECT{0, 0, mainW, clientH});
            out.push_back(std::move(t));
        }
        // 边栏：16:9 小窗竖排，滚轮滚动（钳制在内容范围）
        if (hasSide) {
            int tileH = S(112);
            int step  = tileH + gap;
            int total = (int)sideSpecs.size() * step - gap;
            int scroll = std::clamp(sidebarScroll, 0, std::max(0, total - clientH));
            for (int i = 0; i < (int)sideSpecs.size(); ++i) {
                int y = i * step - scroll;
                if (y + tileH < 0 || y > clientH) continue;
                RECT rc{clientW - sidebarW, y, clientW - S(4), y + tileH};
                if (rc.right <= rc.left) continue;
                render::TileDraw t;
                SpecToTile(sideSpecs[i], &t, rc);
                out.push_back(std::move(t));
            }
        }
        return out;
    }

    // ---------- 宫格模式（铺满窗口：无外边距，只有格间缝；单格=整窗） ----------
    int n = (int)sideSpecs.size();
    if (n <= 0) return out;
    int cols = 1, rows = 1;
    if (n == 2) {
        cols = 2;
    } else if (n <= 4) {
        cols = 2, rows = 2;
    } else if (n <= 6) {
        cols = 3, rows = 2;
    } else {
        cols = 3, rows = 3;
    }
    int gap   = S(6);
    int cellW = (clientW - gap * (cols - 1)) / cols;
    int cellH = (clientH - gap * (rows - 1)) / rows;
    if (cellW <= 0 || cellH <= 0) return out;

    for (int i = 0; i < n; ++i) {
        int r = i / cols, c = i % cols;
        RECT rc{c * (cellW + gap), r * (cellH + gap), c * (cellW + gap) + cellW,
                r * (cellH + gap) + cellH};
        render::TileDraw t;
        SpecToTile(sideSpecs[i], &t, rc);
        out.push_back(std::move(t));
    }
    return out;
}

}  // namespace vm::ui
