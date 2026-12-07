// =============================================================================
// 会议画面布局算法（设计文档 docs/design_ui.md 4.1/6）
//
// 两种模式：
//   宫格：1=满屏 / 2=左右 / 3-4=2×2 / 5-6=3×2 / 7-9=3×3
//   共享：主区域 = 屏幕流铺满左侧，右侧 200DIP 边栏竖排小窗（滚轮滚动）
// 输入为 UI 状态（TileSpec），输出渲染 tile 列表（物理像素）。
// =============================================================================
#pragma once

#include "../media/d3d11_renderer.h"

#include <string>
#include <vector>

namespace vm::ui {

// UI 侧的一格描述（App 组装；ComputeLayout 转成渲染 TileDraw）
struct TileSpec {
    enum class Kind { Video, Screen, Placeholder } kind = Kind::Placeholder;
    std::shared_ptr<render::Stream> stream;   // 可空 = 纯占位
    std::string label;                        // 昵称（UTF-8）
    bool videoOff  = false;                   // 摄像头已关 → 头像占位
    bool paused    = false;                   // 信令层暂停
    bool muted     = false;                   // 静音徽标
    bool speaking  = false;                   // 发言高亮
    bool shareBadge = false;                  // "您正在共享屏幕"（仅本地共享的主区）
};

// mainSpec 非空 → 共享模式（mainSpec 占主区域，其余进右侧边栏）；否则宫格。
// sidebarScroll 由调用方钳制后传入（像素）。
std::vector<render::TileDraw> ComputeLayout(const std::vector<TileSpec>& sideSpecs,
                                            const TileSpec* mainSpec, int clientW,
                                            int clientH, UINT dpi, int sidebarScroll);

}  // namespace vm::ui
