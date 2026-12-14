#include "key_message.h"

namespace bitxr {
namespace {

constexpr uint64_t kShowMs = 2000;
constexpr float kYDeg = -10;
constexpr float kMetresPerPixel = 0.328f / 500;  // as the stats panel, whose text is a bit smaller

}  // namespace

KeyMessage& KeyMessage::get() {
    static KeyMessage* m = new KeyMessage;  // never destroyed: its thread may outlive static destructors
    return *m;
}

void KeyMessage::show(const std::string& text) {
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

const XrCompositionLayerBaseHeader* KeyMessage::layer(XrSession session, ID3D11DeviceContext* imm) {
    if (!active() || !imm) return nullptr;
    if (!m_quad.create(session)) {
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
        if (!m_upload.empty() && m_quad.upload(imm, m_upload)) {
            m_upload.clear();
            m_wanted = false;
            m_until = now + kShowMs;
        }
    }
    if (now >= m_until) m_until = 0;
    return m_until ? m_quad.at(0, kYDeg, kW * kMetresPerPixel) : nullptr;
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
