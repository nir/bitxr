#include "key_message.h"

namespace bitxr {
namespace {

constexpr float kYDeg = -10;
constexpr float kMetresPerPixel = 0.328f / 500;  // as the stats panel, whose text is a bit smaller
constexpr int kGap = 6;  // pixels between the two controllers' rows

}  // namespace

KeyMessage& KeyMessage::get(int row) {
    // Never destroyed: their threads may outlive static destructors.
    static KeyMessage* const m[kRows] = {new KeyMessage(kMiddle), new KeyMessage(kLeft), new KeyMessage(kRight)};
    return *m[row];
}

void KeyMessage::show(const std::string& text, uint32_t ms) {
    if (m_row == kMiddle) get(kLeft).hide(), get(kRight).hide();
    else get(kMiddle).hide();
    m_showMs = ms;
    m_wanted = true;
    m_upload.clear();
    {
        std::lock_guard lock(m_wm);
        m_text = text;
        m_havePx = false;
        if (!m_thread.joinable()) {
            m_stop = false;
            m_thread = std::thread([this] { worker(); });
        }
    }
    m_cv.notify_one();
}

void KeyMessage::worker() {
    for (;;) {
        std::string text;
        {
            std::unique_lock lock(m_wm);
            m_cv.wait(lock, [this] { return m_stop || !m_text.empty(); });
            if (m_stop) return;
            text.swap(m_text);
        }
        std::vector<uint32_t> px;
        {
            Board board(kW, kH);
            int half = 0;
            if (HDC dc = board.dc()) {
                HFONT f = Board::font(34, FW_SEMIBOLD);
                HGDIOBJ old = SelectObject(dc, f);
                SIZE sz = {};
                GetTextExtentPoint32A(dc, text.c_str(), (int)text.size(), &sz);
                half = sz.cx / 2 + 26;
                SetTextColor(dc, Board::kInk);
                SetTextAlign(dc, TA_CENTER | TA_BASELINE);
                TextOutA(dc, kW / 2, 46, text.c_str(), (int)text.size());
                SelectObject(dc, old);
                DeleteObject(f);
            }
            board.finish(kW / 2 - half, kW / 2 + half, px);
        }
        std::lock_guard lock(m_wm);
        if (!m_text.empty()) continue;  // another one came meanwhile
        m_px.swap(px);
        m_havePx = true;
    }
}

const XrCompositionLayerBaseHeader* KeyMessage::layer(XrSession session, const QuadGpu& gpu) {
    if (!active() || !gpu) return nullptr;
    if (!m_quad.create(session, gpu)) {
        m_wanted = false;
        m_until = 0;
        return nullptr;
    }
    const uint64_t now = GetTickCount64();
    if (m_wanted) {
        {
            std::lock_guard lock(m_wm);
            if (m_havePx) m_upload.swap(m_px);
            m_havePx = false;
        }
        if (!m_upload.empty() && m_quad.upload(gpu, m_upload)) {
            m_upload.clear();
            m_wanted = false;
            m_until = now + m_showMs;
        }
    }
    if (now >= m_until) m_until = 0;
    if (!m_until) return nullptr;
    constexpr float kHalfRowDeg = (kH + kGap) / 2.0f * kMetresPerPixel / HeadQuad::kDistance * 180 / 3.14159265f;
    return m_quad.at(0, kYDeg + (m_row == kLeft ? kHalfRowDeg : m_row == kRight ? -kHalfRowDeg : 0), kW * kMetresPerPixel);
}

void KeyMessage::refused(XrResult res) {
    m_quad.refused(res);
    m_wanted = false;
    m_until = 0;
}

void KeyMessage::sessionOver() {
    m_quad.destroy();
    m_quad.retry();
    m_wanted = false;
    m_until = 0;
}

void KeyMessage::shutdown() {
    {
        std::lock_guard lock(m_wm);
        m_stop = true;
    }
    m_cv.notify_one();
    if (m_thread.joinable()) m_thread.join();
    std::lock_guard lock(m_wm);
    m_text.clear();
    m_havePx = false;
}

}  // namespace bitxr
