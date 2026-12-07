// =============================================================================
// 文字/图标纹理 atlas（UI 叠加层渲染的基础设施）
//
// 背景：渲染宿主是 BLT 交换链（纯 D3D），不能直接用 GDI 画字（FLIP/DISCARD
// 交换链与 GDI 混用会闪烁/失效）。方案：GDI 把文字/图标画进黑底 DIB（白字，
// 灰度 AA），亮度即覆盖率 → 打包进一张 R8 alpha atlas 纹理，绘制时由
// psMask 像素着色器用"颜色 × alpha"上色叠加。
//
// 线程约定：仅渲染线程调用（GDI DC、D3D 纹理都归渲染线程所有）。
// 缓存策略：compose 每帧 Intern→Get（命中缓存零开销）；atlas 写满时整体
// 重置（id 仅在当帧内有效），下一帧自动重建，调用方无感。
// =============================================================================
#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace vm::ui {

class TextAtlas {
public:
    struct Glyph {
        float u0 = 0, v0 = 0, u1 = 0, v1 = 0;  // atlas 内 UV 区间
        int   w  = 0, h  = 0;                  // 像素尺寸
    };

    void Init(Microsoft::WRL::ComPtr<ID3D11Device> device);
    void Shutdown();

    // 普通文字（微软雅黑，灰度 AA；UTF-8 输入）
    int InternText(const std::string& utf8, int pxHeight, bool bold = false);
    // Segoe MDL2 Assets 图标（slashed=true 叠加斜线 = "off" 态）
    int InternIcon(wchar_t code, int pxHeight, bool slashed = false);
    // 实心圆（占位头像底色）
    int InternCircle(int pxSize);

    // 一帧的 Intern 结束后调用：DIB → R8 纹理上传（仅在脏时发生）
    void Flush(Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx);

    const Glyph& Get(int id) const;
    ID3D11ShaderResourceView* Srv() const { return srv_.Get(); }
    bool Dirty() const { return dirty_; }  // 有未上传的新条目

    // UTF-8 → UTF-16（头像首字等用；也供渲染器/app 复用）
    static std::wstring Utf8ToWide(const std::string& utf8);

private:
    int Intern(const std::string& key, int w, int h,
               const std::function<void(HDC, int x, int y)>& paint);
    void EnsureSpace(int w, int h);
    HFONT GetFont(int style, int pxHeight);  // style: 0=雅黑 1=雅黑粗 2=MDL2

    static constexpr int kW = 1024, kH = 1024;

    Microsoft::WRL::ComPtr<ID3D11Device>           device_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D>        tex_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv_;
    bool dynamicTex_ = false;  // DYNAMIC 纹理（Map 上传）；创建失败回退 DEFAULT

    HDC   hdc_  = nullptr;
    HBITMAP dib_ = nullptr;   // 32bpp top-down，黑底白字
    void*  dibBits_ = nullptr;

    HFONT fontText_ = nullptr, fontTextBold_ = nullptr, fontIcon_ = nullptr;
    int   fontTextH_ = 0, fontTextBoldH_ = 0, fontIconH_ = 0;  // 当前字号（变更才重建）

    int cursorX_ = 0, cursorY_ = 0, rowH_ = 0;   // 线性打包游标
    bool dirty_ = false;

    std::vector<Glyph>                     entries_;
    std::unordered_map<std::string, int>   cache_;
};

}  // namespace vm::ui
