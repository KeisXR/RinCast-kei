#include "window.h"

#include <algorithm>
#include <cstring>

namespace rv {

void WindowManager::RenderChrome(Window& w, HitZone hover) {
    const int cw = 600, ch = 60;
    if (!w.chromeRt.fbo) w.chromeRt.Create(cw, ch, GL_SRGB8_ALPHA8, false, true);
    glBindFramebuffer(GL_FRAMEBUFFER, w.chromeRt.fbo);
    glViewport(0, 0, cw, ch);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    m_r->Begin(cw, ch);
    // Fixed physical size for the handle regardless of window width.
    const float pxPerM = cw / w.widthM;
    const float handleW = std::min(cw * 0.5f, 0.16f * pxPerM);
    const bool handleHot = hover == HitZone::Handle;
    if (!ReducedChrome(w))  // (as in Raycast)
        m_r->RectFill({cw / 2.f - handleW / 2, ch / 2.f - 5, handleW, 10}, handleHot ? Color(1, 1, 1, 1) : Color(1, 1, 1, 0.7f), 2);
    if (w.pinnable) {
        const bool hot = hover == HitZone::Pin;
        const Color pinColor = w.pinned ? Color(0.42f, 0.7f, 1.f, 1.f) : Color(1, 1, 1, hot ? 1.f : 0.55f);
        if (hot || w.pinned)
            m_r->RectFill({cw * WindowManager::kPinLeft, 4, cw * (WindowManager::kPinRight - WindowManager::kPinLeft), ch - 8.f}, Color(0.12f, 0.2f, 0.32f, hot ? 0.85f : 0.55f), 8);
        m_r->Icon("push_pin", cw * 0.8f, ch / 2.f, 34, pinColor);
    }
    if (w.closable) {
        const bool hot = hover == HitZone::Close;
        const float left = cw * WindowManager::kCloseLeft, width = cw * (WindowManager::kCloseRight - WindowManager::kCloseLeft);
        if (hot) m_r->RectFill({left, 4, width, ch - 8.f}, Color(0.66f, 0.13f, 0.1f, 0.85f), 8);
        m_r->Icon("close", left + width / 2, ch / 2.f, 34, Color(1, 1, 1, hot ? 1.f : 0.55f));
    }
    if (w.resizable) {  // always there, so it can be found: faint until pointed at
        const Color c = hover == HitZone::None ? Color(1, 1, 1, 0.3f) : Color(1, 1, 1, 0.6f);
        const float s = std::min(48.f, 0.05f * pxPerM);
        m_r->RectFill({6, 4, s, 8}, hover == HitZone::ResizeLeft ? Color(1, 1, 1, 0.95f) : c, 1);
        m_r->RectFill({6, 4, 8, s * 0.6f}, hover == HitZone::ResizeLeft ? Color(1, 1, 1, 0.95f) : c, 1);
        m_r->RectFill({cw - 6 - s, 4, s, 8}, hover == HitZone::ResizeRight ? Color(1, 1, 1, 0.95f) : c, 1);
        m_r->RectFill({cw - 14.f, 4, 8, s * 0.6f}, hover == HitZone::ResizeRight ? Color(1, 1, 1, 0.95f) : c, 1);
    }
    m_r->End();
    glBindTexture(GL_TEXTURE_2D, w.chromeRt.color.id);
    glGenerateMipmap(GL_TEXTURE_2D);
}

void WindowManager::RenderCanvases(float dt, float time) {
    for (auto& wp : m_windows) {
        Window& w = *wp;
        if (w.appear < 0.01f && !w.visible) continue;
        if (w.canvasLayer) continue;
        if (w.showChrome && w.chromeShow > 0.01f) RenderChrome(w, m_chromeHover[w.id]);
        w.canvasRedrawn = false;
        if (w.kind != WindowKind::Ui || !w.build) continue;
        const int rw = int(w.canvasW * w.rtScale), rh = int(w.canvasH * w.rtScale);
        const bool resized = w.rt.color.width != rw || w.rt.color.height != rh;
        // Drawn every frame only while it can change from one to the next: pointed at (hover,
        // clicks, scrolling, typing), a moment after, while something on it animates (needsRedraw
        // from the last drawing) and while it fades in or out. Otherwise ten times a second, soon
        // enough for news from the PC. All of them every frame, supersampled and mipmapped, kept
        // the GPU busy for nothing.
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
    if (w.kind != WindowKind::Ui || !w.build) return;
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
        if (w->showChrome && w->chromeRt.fbo && (w->movable || w->resizable) && w->chromeShow > 0.01f) {
            PanelDraw c;
            c.pose = w->ChromePose();
            c.width = w->widthM * s;
            c.height = w->ChromeHeightM() * s;
            c.texture = w->chromeRt.color.id;
            c.opacity = w->appear * w->chromeShow;
            scene.Panel(c);
        }
    }
    // What's drawn next (lasers, cursors) lies on the windows and mustn't fight them for depth.
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
}

}  // namespace rv
