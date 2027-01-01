// The Eye tracking page. Included by main.cpp among its pages, so it uses the
// app's own widgets.

// What eye tracking is doing, in plain words.
std::string eyeStatus(const App& a) {
    EyeStatus live;
    if (!readEyeStatus(live)) return a.dcs ? "DCS is running, but not in VR with BitXR." : "DCS is not running.";
    std::string text = eye::describe(live.status);
    if (live.status == eye::Status::kNoExtension)
        text += " Steam Frame: turn on eye tracking in the headset and, in Steam Link's settings, sharing eye tracking "
                "data with other apps on this PC. Then start DCS again.";
    if (live.status == eye::Status::kFollowing || live.status == eye::Status::kNoGaze) {
        char more[96];
        snprintf(more, sizeof(more), " A valid gaze in %u%% of the frames, %.0f ring moves a second.",
                 (unsigned)live.validPct, live.movesPerSec);
        text += more;
    }
    return text;
}

void pageEye(App& a, float width) {
    EyeSettings& s = a.cfg.eye;
    const bool layerOn = pageOn(a);
    const bool own = s.inner >= 0 || s.outer >= 0 || s.edge >= 0;  // ring sizes of its own
    // The sizes in force: its own where set, else the geometry rings'.
    float inner = s.inner >= 0 ? s.inner : a.cfg.vrsInner;
    float outer = std::max(s.outer >= 0 ? s.outer : a.cfg.vrsOuter, inner);
    float edge = std::max(s.edge >= 0 ? s.edge : a.cfg.vrsEdge, outer);
    {
        // The Geometry page's preview, with these rings around straight ahead.
        const Config saved = a.cfg;
        a.cfg.vrsInner = inner, a.cfg.vrsOuter = outer, a.cfg.vrsEdge = edge;
        a.cfg.vrsCenterX = a.cfg.vrsCenterY = 0;
        updatePreview(a);
        a.cfg = saved;
    }
    CardScope card = beginCard(width);
    const float in = width - 2 * padX();
    ImVec2 t0 = ImGui::GetCursorScreenPos();
    ImGui::PushFont(g_title);
    ImGui::TextUnformatted("Eye tracking");
    const float titleH = ImGui::GetItemRectSize().y;
    ImGui::PopFont();
    if (labelledSwitch("##eye", "Turn on", s.tracking, t0.x + in, t0.y + (titleH - S(28)) * 0.5f, nullptr, layerOn)) {
        s.tracking = !s.tracking;
        writeIni(a);
    }
    softText("With a headset that tracks your eyes, the full detail area follows where you look instead of sitting in "
             "one place. That lets it be smaller, which saves more GPU time. Without eye tracking nothing changes: the "
             "rings of the Geometry page stay where they are, and your gaze isn't read.");
    ImGui::Dummy(ImVec2(0, S(4)));
    leadText(in, "Now:", eyeStatus(a).c_str());
    if (!a.eyeSaved) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(kOrange));
        ImGui::TextWrapped("Your last change couldn't be saved to eye-tracking.ini.");
        ImGui::PopStyleColor();
    }
    ImGui::Dummy(ImVec2(0, S(6)));
    ImVec2 top = ImGui::GetCursorScreenPos();
    float imgW = 0, imgH = S(120);
    if (a.previewSrv) {
        const float aspect = float(a.previewH) / a.previewW;
        imgH = std::min(in * 0.5f * aspect, S(120));
        imgW = imgH / aspect;
        ImGui::GetWindowDrawList()->AddImageRounded((ImTextureID)(intptr_t)a.previewSrv.Get(), top,
                                                   ImVec2(top.x + imgW, top.y + imgH), ImVec2(0, 0), ImVec2(1, 1),
                                                   IM_COL32_WHITE, S(kCtrlR));
    }
    ImGui::SetCursorScreenPos(ImVec2(top.x + imgW + S(22), top.y));
    softText("The rings while you look straight ahead. They move with your eyes, and widen toward your nose as on the "
             "Geometry page.");
    ImGui::SetCursorScreenPos(ImVec2(top.x, top.y + imgH + S(10)));
    ImGui::Dummy(ImVec2(0, 0));
    // Help line: the hovered slider's help. One line tall, so nothing jumps.
    {
        const ImVec2 p = ImGui::GetCursorScreenPos();
        softText(a.help ? a.help : "Sizes are degrees around where you look.");
        ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + 2 * ImGui::GetTextLineHeightWithSpacing() + S(6)));
        ImGui::Dummy(ImVec2(0, 0));
    }
    if (switchRow("##eyesame", "Same sizes as the geometry rings",
                  "Off: the rings have sizes of their own while your eyes are tracked. Smaller ones save more; grow "
                  "them if you notice the edge.",
                  !own, in, layerOn)) {
        if (own)
            s.inner = s.outer = s.edge = -1;
        else
            s.inner = inner, s.outer = outer, s.edge = edge;
        writeIni(a);
    }
    bool ch = false;
    ch |= sliderRow(a, "Full detail", "Full detail: size of the full detail area around where you look.", "##eyeinner",
                    &inner, 0.0f, 50.0f, "%.0f\xC2\xB0", in, layerOn && own);
    if (outer < inner) outer = inner;
    ch |= sliderRow(a, "VRS x2", "VRS x2: outer edge of the VRS x2 area. Everything beyond it is VRS x4.", "##eyeouter",
                    &outer, 0.0f, 60.0f, "%.0f\xC2\xB0", in, layerOn && own);
    if (outer < inner) inner = outer;
    if (edge < outer) edge = outer;
    ch |= sliderRow(a, "VRS x4",
                    "VRS x4: outer edge of the VRS x4 area. Everything beyond it is VRS x16. 90 turns VRS x16 off.",
                    "##eyeedge", &edge, 0.0f, 90.0f, "%.0f\xC2\xB0", in, layerOn && own);
    if (edge < outer) {
        outer = edge;
        if (inner > outer) inner = outer;
    }
    if (ch && own) {
        s.inner = std::round(inner), s.outer = std::round(outer), s.edge = std::round(edge);
        a.pending = true;
    }
    divider(in);
    softText("A shortcut to switch eye tracking in flight is on the Keyboard page. More settings (how far and how often "
             "the rings move, blinks, a correction of the gaze) go into eye-tracking.ini, next to bitxr.ini; "
             "bitxr.ini.example explains them.");
    endCard(card);
    layerNotice(a);
}
