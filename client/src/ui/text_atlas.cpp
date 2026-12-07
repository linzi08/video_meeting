// =============================================================================
// 文字/图标纹理 atlas —— 实现（设计说明见 text_atlas.h）
// =============================================================================
#include "text_atlas.h"

#include "../util/log.h"

#include <cstring>

namespace vm::ui {

static const char* TAG = "atlas";

// -----------------------------------------------------------------------------
// 基础设施
// -----------------------------------------------------------------------------
void TextAtlas::Init(Microsoft::WRL::ComPtr<ID3D11Device> device) {
    device_ = device;

    // 全尺寸 DIB：黑底，GDI 画白字（灰度 AA）→ 亮度即 alpha
    BITMAPV5HEADER bh = {};
    bh.bV5Size        = sizeof(bh);
    bh.bV5Width       = kW;
    bh.bV5Height      = -kH;          // 负 = top-down
    bh.bV5Planes      = 1;
    bh.bV5BitCount    = 32;
    bh.bV5Compression = BI_BITFIELDS;
    bh.bV5RedMask     = 0x00FF0000;
    bh.bV5GreenMask   = 0x0000FF00;
    bh.bV5BlueMask    = 0x000000FF;
    bh.bV5AlphaMask   = 0xFF000000;
    HDC screenDc = GetDC(nullptr);
    dib_ = CreateDIBSection(screenDc, (BITMAPINFO*)&bh, DIB_RGB_COLORS, &dibBits_, nullptr, 0);
    ReleaseDC(nullptr, screenDc);
    hdc_ = CreateCompatibleDC(nullptr);
    SelectObject(hdc_, dib_);
    SetBkColor(hdc_, RGB(0, 0, 0));
    SetTextColor(hdc_, RGB(255, 255, 255));
    SetBkMode(hdc_, TRANSPARENT);

    // R8 atlas 纹理
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = kW; td.Height = kH;
    td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8_UNORM;
    td.SampleDesc = {1, 0};
    td.Usage = D3D11_USAGE_DYNAMIC;   // Map/WRITE_DISCARD 上传（脏时整张刷）
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    dynamicTex_ = SUCCEEDED(device_->CreateTexture2D(&td, nullptr, tex_.ReleaseAndGetAddressOf()));
    if (!dynamicTex_) {
        td.Usage = D3D11_USAGE_DEFAULT;
        td.CPUAccessFlags = 0;
        device_->CreateTexture2D(&td, nullptr, tex_.ReleaseAndGetAddressOf());
    }
    device_->CreateShaderResourceView(tex_.Get(), nullptr, srv_.ReleaseAndGetAddressOf());

    LOGT(TAG, "atlas 初始化完成 (%dx%d, dynamic=%d)", kW, kH, (int)dynamicTex_);
}

void TextAtlas::Shutdown() {
    if (hdc_) { DeleteDC(hdc_); hdc_ = nullptr; }
    if (dib_) { DeleteObject(dib_); dib_ = nullptr; }
    if (fontText_)     { DeleteObject(fontText_); fontText_ = nullptr; }
    if (fontTextBold_) { DeleteObject(fontTextBold_); fontTextBold_ = nullptr; }
    if (fontIcon_)     { DeleteObject(fontIcon_); fontIcon_ = nullptr; }
    tex_.Reset(); srv_.Reset(); device_.Reset();
    entries_.clear(); cache_.clear();
}

std::wstring TextAtlas::Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), (int)utf8.size(), &w[0], n);
    return w;
}

HFONT TextAtlas::GetFont(int style, int pxHeight) {
    // 字号变更时重建（字号数量少：13/12/14/22/56 几档）
    if (style == 0 && fontText_ && fontTextH_ == pxHeight) return fontText_;
    if (style == 1 && fontTextBold_ && fontTextBoldH_ == pxHeight) return fontTextBold_;
    if (style == 2 && fontIcon_ && fontIconH_ == pxHeight) return fontIcon_;

    HFONT f = CreateFontW(-pxHeight, 0, 0, 0,
                          style == 1 ? FW_SEMIBOLD : FW_NORMAL,
                          FALSE, FALSE, FALSE,
                          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                          CLIP_DEFAULT_PRECIS,
                          ANTIALIASED_QUALITY,     // 灰度 AA（ClearType 会有彩色边，luma 化后脏）
                          DEFAULT_PITCH,
                          style == 2 ? L"Segoe MDL2 Assets" : L"Microsoft YaHei UI");
    if (!f) return nullptr;

    switch (style) {
        case 0:
            if (fontText_) DeleteObject(fontText_);
            fontText_ = f; fontTextH_ = pxHeight; break;
        case 1:
            if (fontTextBold_) DeleteObject(fontTextBold_);
            fontTextBold_ = f; fontTextBoldH_ = pxHeight; break;
        default:
            if (fontIcon_) DeleteObject(fontIcon_);
            fontIcon_ = f; fontIconH_ = pxHeight; break;
    }
    return f;
}

// -----------------------------------------------------------------------------
// Intern（打包 + 缓存）
// -----------------------------------------------------------------------------
void TextAtlas::EnsureSpace(int w, int h) {
    if (cursorX_ + w <= kW) return;
    // 换行
    cursorX_ = 0;
    cursorY_ += rowH_;
    rowH_ = 0;
    if (cursorY_ + h <= kH) return;
    // 写满 → 整体重置（id 失效由调用方约定：id 仅当帧有效）
    LOGT(TAG, "atlas 写满，重置打包区（下一帧自动重建）");
    entries_.clear();
    cache_.clear();
    std::memset(dibBits_, 0, (size_t)kW * kH * 4);
    cursorX_ = cursorY_ = rowH_ = 0;
    dirty_ = true;
}

int TextAtlas::Intern(const std::string& key, int w, int h,
                      const std::function<void(HDC, int, int)>& paint) {
    auto it = cache_.find(key);
    if (it != cache_.end()) return it->second;

    if (w <= 0 || h <= 0 || w >= kW || h >= kH) return -1;  // 超过整张 atlas，放弃
    EnsureSpace(w, h);

    int id = (int)entries_.size();
    paint(hdc_, cursorX_, cursorY_);
    entries_.push_back({(float)cursorX_ / kW, (float)cursorY_ / kH,
                        (float)(cursorX_ + w) / kW, (float)(cursorY_ + h) / kH, w, h});
    cache_[key] = id;

    cursorX_ += w + 2;                 // 2px 间隔防采样渗色
    if (h > rowH_) rowH_ = h;
    dirty_ = true;
    return id;
}

int TextAtlas::InternText(const std::string& utf8, int pxHeight, bool bold) {
    if (utf8.empty()) return -1;
    HFONT f = GetFont(bold ? 1 : 0, pxHeight);
    if (!f) return -1;
    std::wstring w = Utf8ToWide(utf8);

    HFONT old = (HFONT)SelectObject(hdc_, f);
    SIZE sz = {};
    GetTextExtentPoint32W(hdc_, w.c_str(), (int)w.size(), &sz);
    SelectObject(hdc_, old);

    std::string key = "t|" + utf8 + "|" + std::to_string(pxHeight) + (bold ? "|b" : "");
    int width = sz.cx > 0 ? sz.cx : 1, height = sz.cy > 0 ? sz.cy : pxHeight;
    return Intern(key, width, height, [&](HDC hdc, int x, int y) {
        HFONT o = (HFONT)SelectObject(hdc, f);
        TextOutW(hdc, x, y, w.c_str(), (int)w.size());
        SelectObject(hdc, o);
    });
}

int TextAtlas::InternIcon(wchar_t code, int pxHeight, bool slashed) {
    HFONT f = GetFont(2, pxHeight);
    if (!f) return -1;
    // MDL2 是图标字体，取方形格子：宽按等高估算（GetTextExtent 也行，方形更稳）
    std::wstring w(1, code);

    HFONT old = (HFONT)SelectObject(hdc_, f);
    SIZE sz = {};
    GetTextExtentPoint32W(hdc_, w.c_str(), 1, &sz);
    SelectObject(hdc_, old);

    int side = sz.cy > 0 ? sz.cy : pxHeight;
    std::string key = "i|" + std::to_string((int)code) + "|" + std::to_string(pxHeight) +
                      (slashed ? "|s" : "");
    return Intern(key, side, side, [&](HDC hdc, int x, int y) {
        HFONT o = (HFONT)SelectObject(hdc, f);
        SetBkMode(hdc, TRANSPARENT);
        TextOutW(hdc, x + (side - sz.cx) / 2, y, w.c_str(), 1);
        if (slashed) {
            // off 态斜线（白，2px）
            HPEN pen = CreatePen(PS_SOLID, std::max(2, side / 12), RGB(255, 255, 255));
            HPEN oldPen = (HPEN)SelectObject(hdc, pen);
            MoveToEx(hdc, x + side / 6, y + side * 5 / 6, nullptr);
            LineTo(hdc, x + side * 5 / 6, y + side / 6);
            SelectObject(hdc, oldPen);
            DeleteObject(pen);
        }
        SelectObject(hdc, o);
    });
}

int TextAtlas::InternCircle(int pxSize) {
    std::string key = "c|" + std::to_string(pxSize);
    return Intern(key, pxSize, pxSize, [&](HDC hdc, int x, int y) {
        HBRUSH br = CreateSolidBrush(RGB(255, 255, 255));
        HBRUSH old = (HBRUSH)SelectObject(hdc, br);
        Ellipse(hdc, x, y, x + pxSize, y + pxSize);
        SelectObject(hdc, old);
        DeleteObject(br);
    });
}

// -----------------------------------------------------------------------------
// Flush：DIB → R8 纹理（亮度 = alpha）
// -----------------------------------------------------------------------------
void TextAtlas::Flush(Microsoft::WRL::ComPtr<ID3D11DeviceContext> ctx) {
    if (!dirty_ || !ctx || !tex_) return;
    dirty_ = false;

    const uint8_t* src = (const uint8_t*)dibBits_;
    if (dynamicTex_) {
        D3D11_MAPPED_SUBRESOURCE mp;
        if (FAILED(ctx->Map(tex_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) return;
        uint8_t* dst = (uint8_t*)mp.pData;
        for (int y = 0; y < kH; ++y) {
            const uint8_t* srow = src + (size_t)y * kW * 4;
            uint8_t*       drow = dst + (size_t)y * mp.RowPitch;
            for (int x = 0; x < kW; ++x) {
                // 白字黑底：亮度 = 覆盖率（灰度 AA）
                uint32_t bgra;
                std::memcpy(&bgra, srow + (size_t)x * 4, 4);
                uint32_t r = (bgra >> 16) & 0xFF, g = (bgra >> 8) & 0xFF, b = bgra & 0xFF;
                drow[x] = (uint8_t)((r * 299 + g * 587 + b * 114) / 1000);
            }
        }
        ctx->Unmap(tex_.Get(), 0);
    } else {
        // DEFAULT 回退：先转 CPU 缓冲再 UpdateSubresource
        static std::vector<uint8_t> buf;
        buf.resize((size_t)kW * kH);
        for (int y = 0; y < kH; ++y) {
            const uint8_t* srow = src + (size_t)y * kW * 4;
            uint8_t*       drow = buf.data() + (size_t)y * kW;
            for (int x = 0; x < kW; ++x) {
                uint32_t bgra;
                std::memcpy(&bgra, srow + (size_t)x * 4, 4);
                uint32_t r = (bgra >> 16) & 0xFF, g = (bgra >> 8) & 0xFF, b = bgra & 0xFF;
                drow[x] = (uint8_t)((r * 299 + g * 587 + b * 114) / 1000);
            }
        }
        ctx->UpdateSubresource(tex_.Get(), 0, nullptr, buf.data(), kW, 0);
    }
}

const TextAtlas::Glyph& TextAtlas::Get(int id) const {
    static const Glyph kEmpty = {};
    if (id < 0 || (size_t)id >= entries_.size()) return kEmpty;
    return entries_[(size_t)id];
}

}  // namespace vm::ui
