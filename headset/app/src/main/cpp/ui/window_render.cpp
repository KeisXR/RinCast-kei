#include "window.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace rv {

void WindowManager::EnsureResizeCornerTextures() {
    if (m_resizeLeftRt.fbo && m_resizeRightRt.fbo) return;
    constexpr int kSize = 64;
    auto drawCorner = [&](RenderTarget& rt, bool left) {
        if (!rt.fbo) rt.Create(kSize, kSize, GL_SRGB8_ALPHA8, false, true);
        glBindFramebuffer(GL_FRAMEBUFFER, rt.fbo);
        glViewport(0, 0, kSize, kSize);
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        m_r->Begin(kSize, kSize);
        const Color white(1.0f, 1.0f, 1.0f, 1.0f);
        constexpr float kStroke = 3.5f;
        constexpr float kRadius = kStroke * 0.5f;
        constexpr float kTop = 10.0f;
        constexpr float kHorizLen = 34.0f;
        constexpr float kVertLen = 22.0f;
        if (left) {
            m_r->RectFill({10.0f, kTop, kHorizLen, kStroke}, white, kRadius);
            m_r->RectFill({10.0f, kTop, kStroke, kVertLen}, white, kRadius);
        } else {
            m_r->RectFill({kSize - 10.0f - kHorizLen, kTop, kHorizLen, kStroke}, white, kRadius);
            m_r->RectFill({kSize - 10.0f - kStroke, kTop, kStroke, kVertLen}, white, kRadius);
        }
        m_r->End();
        glBindTexture(GL_TEXTURE_2D, rt.color.id);
        glGenerateMipmap(GL_TEXTURE_2D);
    };
    drawCorner(m_resizeLeftRt, true);
    drawCorner(m_resizeRightRt, false);
}

void WindowManager::RenderChrome(Window& w, HitZone hover) {
    if (w.resizable) EnsureResizeCornerTextures();
    const ChromePillLayout layout = ComputeChromeLayout(w);
    if (layout.items.empty() || layout.pillPanelWidthM <= 0.0f) return;

    // Fixed physical pixel density (1400 px/m) with uniform 1:1 aspect so circles and icons
    // are never horizontally stretched or squished at any window width.
    constexpr float kPxPerM = 1400.0f;
    const int ch = std::max(48, int(std::round(w.ChromeHeightM() * kPxPerM)));
    const int cw = std::max(ch, int(std::round(layout.pillPanelWidthM * kPxPerM)));

    auto mixU64 = [](uint64_t& h, uint64_t v) {
        h ^= v;
        h *= 1099511628211ULL;
    };
    uint64_t h = 14695981039346656037ULL;
    mixU64(h, uint64_t(cw));
    mixU64(h, uint64_t(ch));
    mixU64(h, uint64_t(hover));
    mixU64(h, uint64_t(layout.items.size()));
    mixU64(h, uint64_t(std::lround(w.ChromeScale() * 1000.f)));
    mixU64(h, uint64_t(std::lround((layout.pillX1 - layout.pillX0) * 1e4f)));
    for (const ChromeItem& item : layout.items) {
        mixU64(h, uint64_t(item.zone));
        mixU64(h, uint64_t(item.active ? 1 : 0) | (uint64_t(item.danger ? 1 : 0) << 1));
        mixU64(h, uint64_t(std::lround(item.cx * 1e4f)));
        mixU64(h, uint64_t(std::lround((item.x1 - item.x0) * 1e4f)));
        if (item.icon) {
            for (const char* p = item.icon; *p; ++p) mixU64(h, uint8_t(*p));
        }
    }
    if (w.chromeRt.fbo && w.chromeRt.color.width == cw && w.chromeRt.color.height == ch && w.chromeHash == h) return;

    if (!w.chromeRt.fbo || w.chromeRt.color.width != cw || w.chromeRt.color.height != ch) {
        w.chromeRt.Destroy();
        w.chromeRt.Create(cw, ch, GL_SRGB8_ALPHA8, false, true);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, w.chromeRt.fbo);
    glViewport(0, 0, cw, ch);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    m_r->Begin(cw, ch);

    const float s = w.ChromeScale();
    const float pillW = (layout.pillX1 - layout.pillX0) * kPxPerM;
    const float pillH = 0.052f * s * kPxPerM;
    const float pillX = cw * 0.5f - pillW * 0.5f;
    const float pillY = (ch - pillH) * 0.5f;
    const float pillRadius = pillH * 0.5f;

    // Soft translucent dark glass pill with crisp 1.5px border.
    m_r->RectBorder({pillX, pillY, pillW, pillH}, Color(0.08f, 0.09f, 0.12f, 0.86f), pillRadius,
                    Color(1.0f, 1.0f, 1.0f, 0.16f), 1.5f * s);

    for (const ChromeItem& item : layout.items) {
        const float cx = cw * 0.5f + item.cx * kPxPerM;
        const float cy = ch * 0.5f;
        const bool hot = hover == item.zone;
        if (item.zone == HitZone::Handle) {
            const float capW = std::min((item.x1 - item.x0) * kPxPerM * 0.78f, 0.084f * s * kPxPerM);
            const float capH = 8.0f * s;
            m_r->RectFill({cx - capW * 0.5f, cy - capH * 0.5f, capW, capH},
                          hot ? Color(1.0f, 1.0f, 1.0f, 0.98f) : Color(1.0f, 1.0f, 1.0f, 0.62f), capH * 0.5f);
            continue;
        }
        if (hot) {
            const Color bg = item.danger ? Color(0.85f, 0.22f, 0.20f, 0.85f) : Color(1.0f, 1.0f, 1.0f, 0.16f);
            m_r->Circle(cx, cy, pillH * 0.40f, bg);
        } else if (item.active) {
            m_r->Circle(cx, cy, pillH * 0.40f, Color(0.18f, 0.72f, 1.0f, 0.22f));
        }
        const Color iconCol = hot ? Color(1.0f, 1.0f, 1.0f, 1.0f)
                                  : (item.active ? Color(0.45f, 0.86f, 1.0f, 0.96f) : Color(1.0f, 1.0f, 1.0f, 0.80f));
        if (item.icon) m_r->Icon(item.icon, cx, cy, 34.0f * s, iconCol);
    }

    m_r->End();
    glBindTexture(GL_TEXTURE_2D, w.chromeRt.color.id);
    glGenerateMipmap(GL_TEXTURE_2D);
    w.chromeHash = h;
    w.chromeRedrawn = true;
}

void WindowManager::RenderCanvases(float dt, float time) {
    for (auto& wp : m_windows) {
        Window& w = *wp;
        w.chromeRedrawn = false;
        if (w.appear < 0.01f && !w.visible) continue;
        if (w.canvasLayer) continue;
        if (HasVisibleChrome(w) && w.chromeShow > 0.01f) RenderChrome(w, m_chromeHover[w.id]);
        w.canvasRedrawn = false;
        if (w.kind != WindowKind::Ui || !w.build) continue;
        const int rw = int(w.canvasW * w.rtScale), rh = int(w.canvasH * w.rtScale);
        const bool resized = w.rt.color.width != rw || w.rt.color.height != rh;
        const PointerState p = m_pointers.count(w.id) ? m_pointers[w.id] : PointerState{};
        const auto active = [](const PointerState& s) { return s.hovering || s.down || s.pressed || s.released; };
        const bool pointed = active(p) || (w.twoHands && (active(w.hands[0]) || active(w.hands[1])));
        if (pointed) w.lastPointedTime = time;
        const bool lively = time - w.lastPointedTime < 0.2f || w.appear < 0.995f || !w.visible;
        w.pendingDt += dt;
        if (!resized && !w.needsRedraw && !lively && time - w.lastRedrawTime < 0.1f) continue;
        const float drawDt = std::min(w.pendingDt, 0.25f);
        w.pendingDt = 0;
        w.lastRedrawTime = time;
        w.needsRedraw = false;
        w.canvasRedrawn = true;
        if (resized) w.rt.Create(rw, rh, GL_SRGB8_ALPHA8, false, true);
        glBindFramebuffer(GL_FRAMEBUFFER, w.rt.fbo);
        glClearColor(0, 0, 0, 0);
        glViewport(0, 0, rw, rh);
        glClear(GL_COLOR_BUFFER_BIT);
        // Widgets work in logical px; the renderer supersamples by rtScale.
        m_r->Begin(rw, rh, w.rtScale);
        m_ui->Begin(w.id, p, drawDt, time);
        w.build(*m_ui, Rect{0, 0, float(w.canvasW), float(w.canvasH)});
        m_ui->End();
        w.needsRedraw = m_ui->WantsRedraw();  // a spinner, a highlight still fading
        m_r->End();
        glBindTexture(GL_TEXTURE_2D, w.rt.color.id);
        glGenerateMipmap(GL_TEXTURE_2D);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void WindowManager::RenderCanvasTo(Window& w, GLuint fbo, int width, int height, float dt, float time) {
    if (!fbo || w.kind != WindowKind::Ui || !w.build) return;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glClearColor(0, 0, 0, 0);
    glViewport(0, 0, width, height);
    glClear(GL_COLOR_BUFFER_BIT);
    m_r->Begin(width, height, float(width) / float(w.canvasW));
    m_ui->Begin(w.id, PointerState{}, dt, time);
    w.build(*m_ui, Rect{0, 0, float(w.canvasW), float(w.canvasH)});
    m_ui->End();
    m_r->End();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void WindowManager::Draw(SceneRenderer& scene, const DesktopPostProcess& videoPost) {
    for (Window* w : m_order) {
        const float s = 0.94f + 0.06f * w->appear;
        PanelDraw p;
        p.pose = w->pose;
        p.width = w->widthM * s;
        p.height = w->HeightM() * s;
        p.radiusM = w->curveRadius;
        p.opacity = w->appear;
        if (w->kind == WindowKind::Ui) {
            p.texture = w->rt.color.id;
            p.cornerRadius = 0;  // the canvas draws its own rounded background
            // Shown by a compositor layer (App::UpdateUiLayers): make room for it.
            p.holePunch = p.holeFromAlpha = w->layerBacked;
            scene.Panel(p);
        } else {
            p.cornerRadius = 0.012f * w->widthM / 1.2f + 0.004f;
            if (w->layerBacked && w->appear > 0.98f) {
                p.holePunch = true;
                scene.Panel(p);
            } else if (w->videoReady) {
                p.source = PanelSource::External;
                p.texture = w->videoTexture;
                std::memcpy(p.crop, w->videoCrop, sizeof(p.crop));
                p.post = videoPost;
                scene.Panel(p);
            } else {
                // Placeholder while the first frame arrives.
                p.texture = 0;
                p.brightness = 0;
                p.source = PanelSource::Texture2D;
                scene.Panel(p);
            }
        }
        if (HasVisibleChrome(*w) && w->chromeShow > 0.01f) {
            const ChromePillLayout layout = ComputeChromeLayout(*w);
            if (w->chromeRt.fbo && layout.pillPanelWidthM > 0.0f) {
                PanelDraw c;
                c.pose = w->ChromePose();
                c.width = layout.pillPanelWidthM * s;
                c.height = w->ChromeHeightM() * s;
                c.texture = w->chromeRt.color.id;
                c.opacity = w->appear * w->chromeShow;
                c.holePunch = c.holeFromAlpha = w->chromeLayerBacked;
                scene.Panel(c);
            }
            if (w->resizable && m_resizeLeftRt.fbo && m_resizeRightRt.fbo) {
                const HitZone hover = m_chromeHover.count(w->id) ? m_chromeHover.at(w->id) : HitZone::None;
                const float cornerW = layout.resizeLeftX1 - (-w->widthM * 0.5f);
                for (bool left : {true, false}) {
                    const HitZone targetZone = left ? HitZone::ResizeLeft : HitZone::ResizeRight;
                    const float alpha = hover == targetZone ? 0.95f : (hover != HitZone::None ? 0.45f : 0.28f);
                    PanelDraw rc;
                    rc.pose = ResizeCornerPose(*w, left, cornerW);
                    rc.width = cornerW * s;
                    rc.height = w->ChromeHeightM() * s;
                    rc.texture = (left ? m_resizeLeftRt : m_resizeRightRt).color.id;
                    rc.opacity = alpha * w->appear * w->chromeShow;
                    scene.Panel(rc);
                }
            }
        }
    }
    // What's drawn next (lasers, cursors) lies on the windows and mustn't fight them for depth.
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
}

}  // namespace rv
