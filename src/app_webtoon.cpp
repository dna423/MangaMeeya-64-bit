#include "app_webtoon.h"
#include "app_navigation.h"
#include "logger.h"
#include "path_sort.h"

#include <psapi.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <mutex>
#include <vector>

namespace mm::app {

// 1. Resize Bridge
void HandleWindowResize(ViewerApp& app, int width, int height) {
    app.renderer.Resize(width, height);
    if (app.viewMode != AppViewMode::ImageView) {
        app.RecomputeThumbLayout();
        app.EnsureThumbSelectedVisible();
        app.LayoutSearchEditControl();
    } else if (app.webtoonMode) {
        app.RecomputeWebtoonLayout(true);
    } else {
        app.ClampScroll();
    }
    app.dirty = true;
}

} // namespace mm::app

// 2. Scroll Physics, Prefetch & Held-Frame Helpers
void ViewerApp::SnapshotHeldFrame() {
    if (viewMode != AppViewMode::ImageView || doc.pages.empty()) return;
    if (webtoonMode) {
        bool anyDecoded = false;
        for (const auto& p : doc.pages) {
            if (p.frame) { anyDecoded = true; break; }
        }
        if (!anyDecoded) return;
        heldFrameValid = true;
        heldWebtoonMode = true;
        heldWebtoonPages = doc.pages;
        heldWebtoonLayout = doc.webtoonLayout;
        heldWebtoonTargetW = GetWebtoonTargetW();
        heldScrollY = scrollY;
        heldPage = mm::PageInput{};
    } else {
        if (currentPage < 0 || currentPage >= (int)doc.pages.size()) return;
        if (!doc.pages[currentPage].frame) return;
        heldFrameValid = true;
        heldWebtoonMode = false;
        heldPage = doc.pages[currentPage];
        GetCurrentScaledSize(heldDstW, heldDstH);
        heldScrollX = scrollX;
        heldScrollY = scrollY;
        heldWebtoonPages.clear();
        heldWebtoonLayout.clear();
    }
}

void ViewerApp::ApplyScrollConfig() {
    mm::ScrollPhysicsParams p;
    p.curveMode = mm::ScrollCurveMode::SmoothDamped;
    p.dampTauSec = 0.068;
    if (webtoonMode) {
        p.smoothScroll = (cfg.wtSmoothScroll != 0);
        p.initialSpeedPxPerSec = cfg.smoothScrollSpeed;
        p.accelPxPerSec2 = cfg.wtSmoothScrollAccel;
        p.maxSpeedPxPerSec = cfg.wtMaxSpeedPxPerSec;
    } else {
        p.smoothScroll = (cfg.smoothScroll != 0);
        p.initialSpeedPxPerSec = cfg.smoothScrollSpeed;
        p.accelPxPerSec2 = cfg.smoothScrollAccel;
        p.maxSpeedPxPerSec = cfg.maxSpeedPxPerSec;
    }
    scroller.SetParams(p);

    // Independent Thumbnails smooth scroll profile (editable under Smooth Scroll -> Thumbnails)
    mm::ScrollPhysicsParams tp;
    tp.curveMode = mm::ScrollCurveMode::SmoothDamped;
    tp.dampTauSec = 0.088;
    tp.smoothScroll = (cfg.thSmoothScroll != 0);
    tp.initialSpeedPxPerSec = 0.0;
    tp.accelPxPerSec2 = cfg.thSmoothScrollAccel;
    tp.maxSpeedPxPerSec = cfg.thMaxSpeedPxPerSec;
    thumbScroller.SetParams(tp);

    // Separate controller D-Pad scroll profile (independent from keyboard/mouse!)
    mm::ScrollPhysicsParams pp;
    pp.curveMode = mm::ScrollCurveMode::SmoothDamped;
    pp.dampTauSec = 0.068;
    pp.smoothScroll = true;
    pp.initialSpeedPxPerSec = 0.0;
    pp.accelPxPerSec2 = cfg.padDpadAccel;
    pp.maxSpeedPxPerSec = cfg.padDpadMaxSpeed;
    pp.initialRepeatDtSec = 0.11; // Matches kRepeatPeriodSec in gamepad.cpp (no initial surge)
    padScroller.SetParams(pp);
}

void ViewerApp::CancelAllScrolls() {
    scroller.Cancel();
    padScroller.Cancel();
    padStickVelX = 0.0;
    padStickVelY = 0.0;
    padStickMoving = false;
    padDpadScrollActive = false;
}

void ViewerApp::FlashOsd(const std::wstring& msg, double sec) {
    osdFlashText = msg;
    osdFlashUntilSec = mm::GetMonotonicTimeSec() + sec;
    dirty = true;
}

void ViewerApp::QueuePage(int idx, int priority, bool speculative) {
    if (idx < 0 || idx >= (int)doc.pages.size()) return;
    if (doc.pages[idx].frame) return;
    mm::CachedPageRequest req;
    req.pageId = doc.pages[idx].pageKey;
    req.imageGen = doc.gen;
    req.pageIndex = idx;
    req.isArchive = doc.isArchive;
    req.containerPath = doc.sourcePath;
    req.containerSize = doc.arcFileSize;
    req.containerMtime = doc.arcMtimeUtc;
    if (doc.isArchive) req.rawIndex = doc.arcEntries[idx].rawIndex;
    else req.looseFilePath = doc.filePaths[idx];
    req.priority = priority;
    req.decodeToTier1 = true;
    req.speculative = speculative;
    req.category = mm::CacheJobCategory::ImagePage;
    cachePool.Enqueue(req);
}

void ViewerApp::GetCurrentSpreadIndices(int& outFirst, int& outSecond, int& outLeft, int& outRight) const {
    outFirst = -1;
    outSecond = -1;
    outLeft = -1;
    outRight = -1;
    int n = (int)doc.pages.size();
    if (n <= 0 || currentPage < 0 || currentPage >= n) return;
    outFirst = currentPage;
    if (cfg.twoPageMode != 0 && !webtoonMode) {
        bool singleCover = (cfg.twoPageCoverSingle != 0 && currentPage == 0);
        if (!singleCover && (currentPage + 1) < n) {
            outSecond = currentPage + 1;
        }
    }
    if (outSecond >= 0 && cfg.twoPageRtl != 0) {
        outLeft = outSecond;
        outRight = outFirst;
    } else {
        outLeft = outFirst;
        outRight = outSecond;
    }
}

void ViewerApp::SchedulePrefetch() {
    if (doc.pages.empty()) return;
    if (!webtoonMode) {
        int p1 = -1, p2 = -1, lIdx = -1, rIdx = -1;
        GetCurrentSpreadIndices(p1, p2, lIdx, rIdx);
        if (p1 >= 0) QueuePage(p1, mm::kPrioCurrentPage);
        if (p2 >= 0) QueuePage(p2, mm::kPrioCurrentPage);
        if (cfg.autoRead == 0) return;
        int stepSpan = (cfg.twoPageMode != 0) ? 2 : 1;
        int maxSpan = std::max(cfg.prepageForward, cfg.prepageBackward) * stepSpan;
        for (int d = 1; d <= maxSpan; d++) {
            if (d <= cfg.prepageForward * stepSpan) QueuePage(currentPage + d, mm::kPrioCurrentPrefetch + d * 2 - 1);
            if (d <= cfg.prepageBackward * stepSpan) QueuePage(currentPage - d, mm::kPrioCurrentPrefetch + d * 2);
        }
        // Cross-archive edge pre-decoding (boosted above +/-3 when near start/end!)
        bool nearEnd = (currentPage >= (int)doc.pages.size() - 3 * stepSpan);
        bool nearStart = (currentPage <= 2 * stepSpan);
        if (!doc.nextSiblingPath.empty()) {
            cachePool.EnqueueSiblingEdges(
                doc.gen, doc.nextSiblingPath, false, nearEnd ? 2 : 1,
                nearEnd ? mm::kPrioBoundaryEdge : mm::kPrioSiblingEdge);
        }
        if (!doc.prevSiblingPath.empty()) {
            cachePool.EnqueueSiblingEdges(
                doc.gen, doc.prevSiblingPath, true, 1,
                nearStart ? mm::kPrioBoundaryEdge : mm::kPrioSiblingEdge);
            cachePool.EnqueueSiblingEdges(
                doc.gen, doc.prevSiblingPath, false, 1,
                mm::kPrioSiblingEdge + 1);
        }
    } else {
        // Queue visible webtoon pages + 3 ahead / 1 behind
        int vh = std::max(1, renderer.ViewportH());
        double top = scrollY - vh;
        double bot = scrollY + vh * 2.5;
        int firstVis = -1, lastVis = -1;
        for (const auto& it : doc.webtoonLayout) {
            if ((double)(it.yTop + it.scaledH) >= top && (double)it.yTop <= bot) {
                if (firstVis < 0) firstVis = it.pageIndex;
                lastVis = it.pageIndex;
                QueuePage(it.pageIndex, mm::kPrioCurrentPage);
            }
        }
        if (cfg.autoRead != 0) {
            int anchorLo = (firstVis >= 0) ? firstVis : std::clamp(currentPage, 0, (int)doc.pages.size() - 1);
            int anchorHi = (lastVis >= 0) ? lastVis : anchorLo;
            if (firstVis < 0) QueuePage(anchorLo, mm::kPrioCurrentPage, false);
            for (int d = 1; d <= 3; d++) QueuePage(anchorHi + d, mm::kPrioCurrentPrefetch + d, false);
            QueuePage(anchorLo - 1, mm::kPrioCurrentPrefetch + 4, false);
            // Prefetch all remaining webtoon pages outward so scrubber % settles to exact strip height
            // (speculative=true keeps Tier-1 capped at 75% of cacheDecodedMB on gigantic archives).
            int nPages = (int)doc.pages.size();
            for (int d = 1; d < nPages; d++) {
                int fwd = anchorHi + 3 + d;
                int bwd = anchorLo - 1 - d;
                if (fwd < nPages) QueuePage(fwd, mm::kPrioCurrentPrefetch + 10 + d, true);
                if (bwd >= 0) QueuePage(bwd, mm::kPrioCurrentPrefetch + 12 + d, true);
            }
            if (!doc.nextSiblingPath.empty() && anchorHi >= nPages - 3) {
                cachePool.EnqueueSiblingEdges(doc.gen, doc.nextSiblingPath, false, 2, mm::kPrioBoundaryEdge);
            }
        }
    }
}

// 3. Webtoon Layout, Viewport Bounds & Async Decode Drains
int ViewerApp::GetWebtoonTargetW() const {
    int vw = std::max(64, renderer.ViewportW());
    return std::max(64, (int)std::llround((double)vw * (double)cfg.webtoonFitWidthPct / 100.0 * userZoom));
}

void ViewerApp::RecomputeWebtoonLayout(bool anchorScroll) {
    if (!webtoonMode || doc.pages.empty()) return;
    std::vector<mm::WebtoonLayoutItem> oldLayout = doc.webtoonLayout;
    int64_t newTotal = mm::ComputeWebtoonLayout(doc.pages, GetWebtoonTargetW(), cfg.webtoonGapPx, 1.4, doc.webtoonLayout);
    (void)anchorScroll;
    doc.totalStripH = newTotal;
    ClampScroll();
}

void ViewerApp::DrainCompletedSizes() {
    std::deque<PageSizeMsg> local;
    {
        std::lock_guard<std::mutex> lock(resMtx);
        local.swap(completedSizes);
    }
    if (local.empty() || !webtoonMode || doc.pages.empty()) return;

    bool changed = false;
    int64_t anchorScrollY = (int64_t)std::floor(scrollY);
    int64_t heightDeltaAbove = 0;
    for (const auto& sm : local) {
        if (sm.gen != doc.gen || sm.width <= 0 || sm.height <= 0) continue;
        int idx = sm.pageIndex;
        if (idx < 0 || idx >= (int)doc.pages.size() ||
            (sm.pageId != 0 && doc.pages[idx].pageKey != sm.pageId)) {
            idx = -1;
            if (sm.pageId != 0) {
                for (size_t i = 0; i < doc.pages.size(); i++) {
                    if (doc.pages[i].pageKey == sm.pageId) { idx = (int)i; break; }
                }
            }
        }
        if (idx < 0) continue;
        auto& p = doc.pages[idx];
        if (p.srcW > 0 && p.srcH > 0) continue;
        if (idx < (int)doc.webtoonLayout.size()) {
            int64_t oldH = doc.webtoonLayout[idx].scaledH;
            int64_t oldY = doc.webtoonLayout[idx].yTop;
            int tw = doc.webtoonLayout[idx].scaledW;
            int64_t newH = std::max<int64_t>(1, (int64_t)std::llround((double)sm.height * (double)tw / (double)sm.width));
            if (!webtoonPageLockedToStep && oldY + oldH <= anchorScrollY + 1) {
                heightDeltaAbove += (newH - oldH);
            }
        }
        p.srcW = sm.width;
        p.srcH = sm.height;
        changed = true;
    }
    if (changed) {
        doc.totalStripH = mm::ComputeWebtoonLayout(doc.pages, GetWebtoonTargetW(), cfg.webtoonGapPx, 1.4, doc.webtoonLayout);
        if (webtoonPageLockedToStep && currentPage >= 0 && currentPage < (int)doc.webtoonLayout.size()) {
            scrollY = (double)doc.webtoonLayout[currentPage].yTop;
        } else if (heightDeltaAbove != 0) {
            scrollY += (double)heightDeltaAbove;
        }
        ClampScroll();
        dirty = true;
    }
}

void ViewerApp::DrainCompletedDecodes() {
    std::deque<DecodedResultMsg> local;
    {
        std::lock_guard<std::mutex> lock(resMtx);
        local.swap(completed);
    }
    if (local.empty()) return;

    for (auto& m : local) {
        if (m.gen != doc.gen || m.pageIndex < 0 || m.pageIndex >= (int)doc.pages.size()) continue;
        if (m.pageId != 0 && doc.pages[m.pageIndex].pageKey != m.pageId) continue;
        if (!m.frame) {
            mm::LogFmt(mm::LogLevel::Warn, "Decode failed page=%d err=%s", m.pageIndex, m.err.c_str());
            continue;
        }
        auto& p = doc.pages[m.pageIndex];
        int64_t oldScaledH = 0;
        int64_t oldYTop = 0;
        bool hadItem = (webtoonMode && m.pageIndex < (int)doc.webtoonLayout.size());
        if (hadItem) {
            oldScaledH = doc.webtoonLayout[m.pageIndex].scaledH;
            oldYTop = doc.webtoonLayout[m.pageIndex].yTop;
        }

        p.srcW = m.frame->width;
        p.srcH = m.frame->height;
        p.contentHash = m.frame->contentHash;
        p.rotation = rotationStore.Get(m.frame->contentHash);
        p.frame = m.frame;
        if (m.pageIndex == currentPage || webtoonMode) {
            heldFrameValid = false;
        }

        // Optional auto-detect Webtoon Mode on first decoded page
        if (!webtoonMode && !webtoonAutoTriggered && m.pageIndex == currentPage &&
            cfg.autoWebtoonRatio > 0.1f && p.srcW > 0 &&
            ((float)p.srcH / (float)p.srcW) >= cfg.autoWebtoonRatio) {
            webtoonMode = true;
            webtoonAutoTriggered = true;
            doc.totalStripH = mm::ComputeWebtoonLayout(doc.pages, GetWebtoonTargetW(), cfg.webtoonGapPx, (double)p.srcH / p.srcW, doc.webtoonLayout);
            scrollX = 0.0;
            scrollY = (currentPage < (int)doc.webtoonLayout.size()) ? (double)doc.webtoonLayout[currentPage].yTop : 0.0;
            mm::LogFmt(mm::LogLevel::Info, "Auto Webtoon triggered: %dx%d ratio=%.2f",
                       p.srcW, p.srcH, (float)p.srcH / (float)p.srcW);
        } else if (webtoonMode) {
            // Zero-jump anchor: shift scrollY if a page above current scrollY changed from estimate -> real height!
            doc.totalStripH = mm::ComputeWebtoonLayout(doc.pages, GetWebtoonTargetW(), cfg.webtoonGapPx, 1.4, doc.webtoonLayout);
            if (webtoonPageLockedToStep && currentPage >= 0 && currentPage < (int)doc.webtoonLayout.size()) {
                scrollY = (double)doc.webtoonLayout[currentPage].yTop;
            } else if (hadItem && m.pageIndex < (int)doc.webtoonLayout.size()) {
                int64_t newScaledH = doc.webtoonLayout[m.pageIndex].scaledH;
                if (oldYTop + oldScaledH <= (int64_t)std::floor(scrollY) + 1) {
                    scrollY += (double)(newScaledH - oldScaledH);
                }
            }
        } else if (m.pageIndex == currentPage) {
            AnchorPageScroll();
        }
        dirty = true;
    }
    ClampScroll();
    SchedulePrefetch();
    UpdateWindowTitle();
}

void ViewerApp::GetCurrentScaledSize(int& dstW, int& dstH) const {
    if (doc.pages.empty() || currentPage < 0 || currentPage >= (int)doc.pages.size()) {
        dstW = dstH = 0;
        return;
    }
    if (cfg.twoPageMode != 0 && !webtoonMode) {
        int p1 = -1, p2 = -1, lIdx = -1, rIdx = -1;
        GetCurrentSpreadIndices(p1, p2, lIdx, rIdx);
        int lw = 0, lh = 0, rw = 0, rh = 0;
        auto effSize = [&](int idx, int& w, int& h) {
            if (idx < 0) { w = h = 0; return; }
            const auto& pg = doc.pages[idx];
            bool odd = ((pg.rotation & 1u) != 0);
            w = odd ? pg.srcH : pg.srcW;
            h = odd ? pg.srcW : pg.srcH;
        };
        int lsW = 0, lsH = 0, rsW = 0, rsH = 0;
        effSize(lIdx, lsW, lsH);
        effSize(rIdx, rsW, rsH);
        mm::ComputeTwoPageScaledSizes(lsW, lsH, rsW, rsH, renderer.ViewportW(), renderer.ViewportH(),
                                      cfg.scaleMode, cfg.twoPageGapPx, userZoom, lw, lh, rw, rh);
        int gap = (lw > 0 && rw > 0) ? cfg.twoPageGapPx : 0;
        dstW = lw + gap + rw;
        dstH = std::max(lh, rh);
        return;
    }
    const auto& p = doc.pages[currentPage];
    bool odd = ((p.rotation & 1u) != 0);
    int sw = odd ? p.srcH : p.srcW;
    int sh = odd ? p.srcW : p.srcH;
    mm::ComputeScaledPageSize(sw, sh, renderer.ViewportW(), renderer.ViewportH(),
                              cfg.scaleMode, userZoom, dstW, dstH);
}

void ViewerApp::GetScrollBounds(double& maxX, double& maxY) const {
    int vw = std::max(1, renderer.ViewportW());
    int vh = std::max(1, renderer.ViewportH());
    if (webtoonMode) {
        maxX = 0.0;
        maxY = std::max(0.0, (double)doc.totalStripH - (double)vh);
    } else {
        int dw = 0, dh = 0;
        GetCurrentScaledSize(dw, dh);
        maxX = std::max(0.0, (double)dw - (double)vw);
        maxY = std::max(0.0, (double)dh - (double)vh);
    }
}

void ViewerApp::ClampScroll() {
    double maxX = 0.0, maxY = 0.0;
    GetScrollBounds(maxX, maxY);
    scrollX = std::clamp(scrollX, 0.0, maxX);
    scrollY = std::clamp(scrollY, 0.0, maxY);
}

void ViewerApp::SavePanLockPosition() {
    double maxX = 0.0, maxY = 0.0;
    GetScrollBounds(maxX, maxY);
    if (maxX > 1.0) panLockFracX = std::clamp(scrollX / maxX, 0.0, 1.0);
    if (maxY > 1.0) panLockFracY = std::clamp(scrollY / maxY, 0.0, 1.0);
}

void ViewerApp::AnchorPageScroll() {
    double maxX = 0.0, maxY = 0.0;
    GetScrollBounds(maxX, maxY);
    mm::ComputeAnchoredScroll(cfg.viewingPosition, cfg.origin, maxX, maxY,
                              panLockFracX, panLockFracY, scrollX, scrollY);
}

void ViewerApp::IssueScrollStep(double dx, double dy, bool isKeyRepeat) {
    webtoonPageLockedToStep = false;
    double maxX = 0.0, maxY = 0.0;
    GetScrollBounds(maxX, maxY);
    double curTargetX = scrollX + scroller.RemainingX();
    double curTargetY = scrollY + scroller.RemainingY();

    double clampedTargetX = std::clamp(curTargetX + dx, 0.0, maxX);
    double clampedTargetY = std::clamp(curTargetY + dy, 0.0, maxY);
    // Never reverse scroll direction if residual target slightly exceeds bounds (e.g. post-resize).
    double applyDX = (dx > 0.0) ? std::max(0.0, clampedTargetX - curTargetX)
                   : (dx < 0.0) ? std::min(0.0, clampedTargetX - curTargetX) : 0.0;
    double applyDY = (dy > 0.0) ? std::max(0.0, clampedTargetY - curTargetY)
                   : (dy < 0.0) ? std::min(0.0, clampedTargetY - curTargetY) : 0.0;
    if (std::fabs(applyDX) < 1e-6 && std::fabs(applyDY) < 1e-6) {
        // Already at bound for this direction: leave any in-flight glide intact (never cancel velocity mid-page!).
        return;
    }
    bool clampedByBound = (std::fabs(applyDX) < std::fabs(dx) - 1e-6) ||
                          (std::fabs(applyDY) < std::fabs(dy) - 1e-6);
    double maxRemX = (dx > 0.0) ? std::max(0.0, maxX - scrollX) : (dx < 0.0) ? std::max(0.0, scrollX) : 0.0;
    double maxRemY = (dy > 0.0) ? std::max(0.0, maxY - scrollY) : (dy < 0.0) ? std::max(0.0, scrollY) : 0.0;
    double maxRemMag = (std::fabs(dy) > 1e-6 && std::fabs(dx) <= 1e-6) ? maxRemY
                     : (std::fabs(dx) > 1e-6 && std::fabs(dy) <= 1e-6) ? maxRemX
                     : -1.0;

    auto res = scroller.AddDelta(applyDX, applyDY, mm::GetMonotonicTimeSec(),
                                 isKeyRepeat, !clampedByBound, maxRemMag);
    if (!scroller.Params().smoothScroll) {
        scrollX += res.dx;
        scrollY += res.dy;
        ClampScroll();
    }
    dirty = true;
}

// 4. Scrub Bar & Webtoon Toggle
bool ViewerApp::IsInScrubRevealZone(int mx, int my) const {
    if (cfg.scrubBarEdge == 0 || viewMode != AppViewMode::ImageView || doc.pages.empty()) return false;
    int vw = std::max(1, renderer.ViewportW());
    int vh = std::max(1, renderer.ViewportH());
    constexpr int kZonePx = 64;
    if (cfg.scrubBarEdge == 1) return my >= vh - kZonePx;
    if (cfg.scrubBarEdge == 2) return mx <= kZonePx;
    if (cfg.scrubBarEdge == 3) return mx >= vw - kZonePx;
    return false;
}

bool ViewerApp::HitTestScrubBar(int mx, int my, double& outFrac, int& outPage, bool clampToTrack) const {
    outFrac = 0.0;
    outPage = 0;
    if (cfg.scrubBarEdge == 0 || viewMode != AppViewMode::ImageView || doc.pages.empty()) return false;
    auto r = mm::ComputeScrubBarRects(renderer.ViewportW(), renderer.ViewportH(), cfg.scrubBarEdge);
    if (!clampToTrack) {
        if (mx < (int)r.barX - 4 || mx > (int)(r.barX + r.barW) + 4 ||
            my < (int)r.barY - 4 || my > (int)(r.barY + r.barH) + 4) {
            return false;
        }
    }
    float frac = r.vertical
        ? ((float)my - r.trackY) / std::max(1.0f, r.trackH)
        : ((float)mx - r.trackX) / std::max(1.0f, r.trackW);
    frac = std::clamp(frac, 0.0f, 1.0f);
    outFrac = (double)frac;
    int n = (int)doc.pages.size();
    outPage = std::clamp((int)std::floor(frac * (double)n), 0, std::max(0, n - 1));
    return true;
}

std::wstring ViewerApp::FormatScrubTooltip(int pageIdx, double pct) const {
    if (webtoonMode) {
        return std::to_wstring((int)std::lround(std::clamp(pct, 0.0, 1.0) * 100.0)) + L"%";
    }
    int n = (int)doc.pages.size();
    int idx = std::clamp(pageIdx, 0, std::max(0, n - 1));
    std::wstring label = std::to_wstring(idx + 1) + L"/" + std::to_wstring(n);
    std::wstring fn;
    if (doc.isArchive && idx < (int)doc.arcEntries.size()) fn = doc.arcEntries[idx].foldedFile;
    else if (!doc.isArchive && idx < (int)doc.filePaths.size()) fn = mm::app::GetLeafNameW(doc.filePaths[idx]);
    if (!fn.empty()) label += L" : " + fn;
    return label;
}

void ViewerApp::ApplyScrubAtCursor(int mx, int my) {
    if (doc.pages.empty()) return;
    double frac = 0.0;
    int page = 0;
    HitTestScrubBar(mx, my, frac, page, true);
    scrubHoverPct = frac;
    scrubHoverPage = page;
    if (webtoonMode) {
        webtoonPageLockedToStep = false;
        double maxX = 0.0, maxY = 0.0;
        GetScrollBounds(maxX, maxY);
        CancelAllScrolls();
        scrollY = std::clamp(frac * maxY, 0.0, maxY);
        SchedulePrefetch();
        dirty = true;
    } else if (page != currentPage) {
        if (!doc.pages[page].frame) SnapshotHeldFrame();
        currentPage = page;
        if (doc.pages[currentPage].frame) heldFrameValid = false;
        CancelAllScrolls();
        AnchorPageScroll();
        ClampScroll();
        SchedulePrefetch();
        UpdateWindowTitle();
        dirty = true;
    } else {
        dirty = true;
    }
}

mm::ScrubBarState ViewerApp::BuildScrubBarState() const {
    mm::ScrubBarState st;
    if (cfg.scrubBarEdge == 0 || viewMode != AppViewMode::ImageView || doc.pages.empty()) return st;
    st.visible = scrubVisible || scrubDragging;
    if (!st.visible) return st;
    st.edge = cfg.scrubBarEdge;
    st.webtoonMode = webtoonMode;
    st.currentPage = currentPage;
    st.totalPages = (int)doc.pages.size();
    if (webtoonMode) {
        double maxX = 0.0, maxY = 0.0;
        GetScrollBounds(maxX, maxY);
        st.webtoonPct = (maxY > 1.0) ? std::clamp(scrollY / maxY, 0.0, 1.0) : 0.0;
    }
    st.hovering = scrubHovering;
    st.hoverPage = scrubHoverPage;
    st.hoverPct = scrubHoverPct;
    st.dragging = scrubDragging;
    if (scrubHovering || scrubDragging) {
        st.tooltipText = FormatScrubTooltip(scrubHoverPage >= 0 ? scrubHoverPage : currentPage,
                                            scrubDragging ? (webtoonMode ? st.webtoonPct : scrubHoverPct) : scrubHoverPct);
    }
    return st;
}

void ViewerApp::ToggleWebtoonMode() {
    webtoonMode = !webtoonMode;
    webtoonAutoTriggered = true;
    CancelAllScrolls();
    if (webtoonMode) {
        doc.totalStripH = mm::ComputeWebtoonLayout(doc.pages, GetWebtoonTargetW(), cfg.webtoonGapPx, 1.4, doc.webtoonLayout);
        scrollX = 0.0;
        scrollY = (currentPage < (int)doc.webtoonLayout.size()) ? (double)doc.webtoonLayout[currentPage].yTop : 0.0;
    } else {
        AnchorPageScroll();
    }
    SchedulePrefetch();
    ApplyScrollConfig();
    UpdateWindowTitle();
    dirty = true;
}

// 5. Window Title & OSD Formatting
void ViewerApp::UpdateWindowTitle() {
    if (!hwnd) return;
    wchar_t buf[512]{};
    if (viewMode == AppViewMode::FolderThumbs) {
        int disp = (thumbSelected >= 0) ? (thumbSelected + 1) : (thumbLastVisited >= 0 ? (thumbLastVisited + 1) : 0);
        std::wstring label = thumbFavoritesView ? L"Favorites" : mm::app::GetLeafNameW(thumbFolderPath);
        std::swprintf(buf, 512, L"[Thumbs %d/%zu] %s  -  MangaMeeyaX64",
                      thumbItems.empty() ? 0 : disp, thumbItems.size(),
                      label.c_str());
    } else if (viewMode == AppViewMode::ArchiveThumbs) {
        int disp = (thumbSelected >= 0) ? (thumbSelected + 1) : (thumbLastVisited >= 0 ? (thumbLastVisited + 1) : 0);
        std::swprintf(buf, 512, L"[Pages %d/%zu] %s  -  MangaMeeyaX64",
                      thumbItems.empty() ? 0 : disp, thumbItems.size(),
                      doc.displayTitle.c_str());
    } else if (doc.pages.empty()) {
        std::swprintf(buf, 512, L"MangaMeeyaX64");
    } else {
        std::swprintf(buf, 512, L"[%d/%zu] %s  -  MangaMeeyaX64%s",
                      currentPage + 1, doc.pages.size(), doc.displayTitle.c_str(),
                      webtoonMode ? L" [WEBTOON]" : L"");
    }
    SetWindowTextW(hwnd, buf);
}

std::wstring ViewerApp::BuildOsdText(double nowSec) const {
    if (nowSec < osdFlashUntilSec && !osdFlashText.empty()) {
        return osdFlashText;
    }
    // Keep thumbnail rows clean & unobstructed (counts live in the window title bar)
    if (viewMode == AppViewMode::FolderThumbs || viewMode == AppViewMode::ArchiveThumbs) {
        return L"";
    }
    if (doc.pages.empty()) return L"Drop an archive or folder to open";
    if (cfg.showOsd == 0 || nowSec >= archiveOsdUntilSec) return L"";
    wchar_t buf[512]{};
    if (cfg.twoPageMode != 0 && !webtoonMode) {
        int p1 = -1, p2 = -1, l = -1, r = -1;
        GetCurrentSpreadIndices(p1, p2, l, r);
        if (p2 >= 0) {
            std::swprintf(buf, 512, L"[%d-%d/%zu]  %s",
                          p1 + 1, p2 + 1, doc.pages.size(), doc.displayTitle.c_str());
            return buf;
        }
    }
    std::swprintf(buf, 512, L"[%d/%zu]  %s",
                  currentPage + 1, doc.pages.size(), doc.displayTitle.c_str());
    return buf;
}

bool ViewerApp::HasPendingOsdTimer(double nowSec) const {
    return (nowSec < osdFlashUntilSec) ||
           (viewMode == AppViewMode::ImageView && cfg.showOsd != 0 && nowSec < archiveOsdUntilSec);
}

// 6. Frame Loop, Physics Stepping & Rendering
void ViewerApp::FrameTick() {
    double now = mm::GetMonotonicTimeSec();
    double frameDt = std::clamp(now - lastLoopTimeSec, 0.0, 0.05);
    lastLoopTimeSec = now;

    DrainCompletedSizes();
    DrainCompletedDecodes();
    DrainCompletedThumbs();
    if (viewMode != AppViewMode::ImageView && searchBarOpen) {
        if (searchRefilterPending && now >= searchNextRefilterSec) {
            ApplySearchFilter(false);
            searchNextRefilterSec = now + 0.12;
        } else if (!searchQuery.empty()) {
            EnsureVisibleSearchThumbsLoaded();
        }
    }

    UpdateGamepad(now, frameDt);

    if (viewMode == AppViewMode::ImageView && padScroller.IsActive()) {
        auto pr = padScroller.Tick(now);
        scrollX += pr.dx;
        scrollY += pr.dy;
        ClampScroll();
        if (webtoonMode) SchedulePrefetch();
        dirty = true;
    }

    if (interactiveZoom && now >= zoomSettleDeadlineSec) {
        interactiveZoom = false;
        dirty = true;
    }

    if (viewMode != AppViewMode::ImageView) {
        if (thumbScroller.IsActive()) {
            auto r = thumbScroller.Tick(now);
            thumbScrollY += r.dy;
            ClampThumbScroll();
            int vs = 0, ve = 0;
            GetVisibleThumbRange(vs, ve);
            int focusIdx = (thumbSelected >= 0) ? thumbSelected : thumbLastVisited;
            if (vs != lastThumbVisStart || ve != lastThumbVisEnd || focusIdx != lastThumbFocusIdx) {
                thumbPool.Reprioritize(thumbViewGen, vs, ve);
                ScheduleThumbArchivePreloads();
            }
            dirty = true;
        }
    } else if (scroller.IsActive()) {
        auto r = scroller.Tick(now);
        scrollX += r.dx;
        scrollY += r.dy;
        ClampScroll();
        if (webtoonMode) SchedulePrefetch();
        dirty = true;
    }

    bool activeHoldEnabled = webtoonMode ? (cfg.wtHoldToScrollEnabled != 0) : (cfg.holdToScrollEnabled != 0);
    if (viewMode == AppViewMode::ImageView && activeHoldEnabled && holdTracker.IsAnyHeld()) {
        double spd = webtoonMode ? cfg.webtoonHoldSpeedPxPerSec : cfg.mangaHoldSpeedPxPerSec;
        double maxSpd = webtoonMode ? cfg.wtMaxSpeedPxPerSec : cfg.maxSpeedPxPerSec;
        if (maxSpd > 0.0) spd = std::min(spd, maxSpd);
        double delayMs = (double)(webtoonMode ? cfg.wtHoldDelayMs : cfg.holdDelayMs);
        auto hr = holdTracker.Tick(now, frameDt, delayMs, spd);
        if (hr.holding) {
            webtoonPageLockedToStep = false;
            CancelAllScrolls();
            double maxX = 0.0, maxY = 0.0;
            GetScrollBounds(maxX, maxY);
            if (mm::ShouldRedirectVerticalToHorizontal(webtoonMode, maxX, maxY) && std::fabs(hr.dy) > 1e-6) {
                double hDir = mm::HorizontalScrollDirForVerticalInput(cfg.viewingPosition, cfg.origin);
                scrollX += hr.dy * hDir;
            } else {
                scrollX += hr.dx;
                scrollY += hr.dy;
            }
            ClampScroll();
            if (webtoonMode) SchedulePrefetch();
            dirty = true;
        }
    }

    UpdateCursorAutoHide(now);

    // Trigger exactly ONE redraw the instant an active OSD/banner timer expires (fixes frozen toasts!)
    std::wstring osdNow = BuildOsdText(now);
    bool osdNowVisible = !osdNow.empty();
    if (osdWasVisible && !osdNowVisible) {
        dirty = true;
    }

    if (dirty || smokeTest) {
        dirty = false;
        osdWasVisible = osdNowVisible;
        mm::RenderSettings rs;
        rs.linearLightLanczos = (cfg.linearLightLanczos != 0);
        rs.antiRinging = cfg.antiRinging;
        rs.bgColorRgb = cfg.bgColorRgb;
        rs.interactiveZoom = interactiveZoom;
        rs.vramBudgetBytes = (size_t)cfg.cacheVramMB * 1024ULL * 1024ULL;
        rs.osdFontSize = cfg.osdFontSize;

        bool devLost = false;
        const std::wstring& osd = osdNow;
        bool usedHeldFrame = false;
        renderer.SetScrubBarState(BuildScrubBarState());
        {
            double sbMaxX = 0.0, sbMaxY = 0.0;
            GetScrollBounds(sbMaxX, sbMaxY);
            float imgTotalH = (float)(sbMaxY + (double)std::max(1, renderer.ViewportH()));
            bool imgSbVis = (viewMode == AppViewMode::ImageView && !doc.pages.empty() && sbMaxY > 1.0 &&
                             ((cfg.imageSidebarMode == 2) ||
                              (cfg.imageSidebarMode == 1 && (imgScrollBarReveal || imgScrollBarDrag))));
            renderer.SetImageScrollbarState(imgSbVis, imgTotalH, scrollY, imgScrollBarHover, imgScrollBarDrag);
        }
        bool profMeasureUpload = (profileStartup && !profFirstImageLogged && viewMode == AppViewMode::ImageView &&
                                  !doc.pages.empty() && doc.pages[currentPage].frame != nullptr);
        double profRenderT0 = profMeasureUpload ? mm::GetMonotonicTimeSec() : 0.0;
        if (viewMode != AppViewMode::ImageView) {
            renderer.SetThumbScrollbarState(thumbScrollBarHover, thumbScrollBarDrag);
            mm::ThumbSearchBarState sbs;
            if (searchBarOpen) {
                sbs.visible = true;
                sbs.subfolders = searchSubfolders;
                sbs.hoverClear = searchClearHover;
                sbs.hoverSubfolders = searchSubHover;
                size_t totalBase = allThumbItems.size() + (searchSubfolders ? crawledSubItems.size() : 0);
                wchar_t cbuf[96]{};
                if (searchSubfolders && crawlStarted && !crawlComplete) {
                    swprintf_s(cbuf, L"%zu / %zu...", thumbItems.size(), totalBase);
                } else {
                    swprintf_s(cbuf, L"%zu / %zu", thumbItems.size(), totalBase);
                }
                sbs.countText = cbuf;
                if (thumbItems.empty() && !searchQuery.empty()) {
                    sbs.emptyMessage = L"No matches for \"" + searchQuery + L"\" \u2014 press Esc to clear.";
                }
            }
            renderer.SetThumbSearchBarState(sbs);
            renderer.RenderThumbnailGrid(thumbCells, thumbLayout, thumbScrollY, rs, osd, devLost);
        } else if (webtoonMode) {
            bool anyCurrent = false;
            for (const auto& p : doc.pages) {
                if (p.frame) { anyCurrent = true; break; }
            }
            if (!anyCurrent && heldFrameValid) {
                usedHeldFrame = true;
                if (heldWebtoonMode) {
                    renderer.RenderWebtoonStrip(heldWebtoonPages, heldWebtoonLayout, heldWebtoonTargetW, heldScrollY, rs, osd, devLost);
                } else {
                    renderer.RenderSinglePage(heldPage, heldDstW, heldDstH, heldScrollX, heldScrollY, rs, osd, devLost);
                }
            } else {
                if (anyCurrent) heldFrameValid = false;
                renderer.RenderWebtoonStrip(doc.pages, doc.webtoonLayout, GetWebtoonTargetW(), scrollY, rs, osd, devLost);
                // Keep currentPage synced with viewport center during free scrolling
                // (skip when StepPage just jumped to yTop[target] so short <vh/2 pages don't trap Left!).
                if (!webtoonPageLockedToStep) {
                    int64_t midY = (int64_t)scrollY + renderer.ViewportH() / 2;
                    for (const auto& it : doc.webtoonLayout) {
                        if (midY >= it.yTop && midY < it.yTop + it.scaledH) {
                            currentPage = it.pageIndex;
                            break;
                        }
                    }
                }
            }
        } else {
            int dw = 0, dh = 0;
            GetCurrentScaledSize(dw, dh);
            mm::PageInput empty;
            const mm::PageInput& pg = (currentPage >= 0 && currentPage < (int)doc.pages.size()) ? doc.pages[currentPage] : empty;
            if (!pg.frame && heldFrameValid) {
                usedHeldFrame = true;
                if (heldWebtoonMode) {
                    renderer.RenderWebtoonStrip(heldWebtoonPages, heldWebtoonLayout, heldWebtoonTargetW, heldScrollY, rs, osd, devLost);
                } else {
                    renderer.RenderSinglePage(heldPage, heldDstW, heldDstH, heldScrollX, heldScrollY, rs, osd, devLost);
                }
            } else if (cfg.twoPageMode != 0) {
                int p1 = -1, p2 = -1, lIdx = -1, rIdx = -1;
                GetCurrentSpreadIndices(p1, p2, lIdx, rIdx);
                const mm::PageInput& lp = (lIdx >= 0) ? doc.pages[lIdx] : empty;
                const mm::PageInput& rp = (rIdx >= 0) ? doc.pages[rIdx] : empty;
                if (!lp.frame && !rp.frame && heldFrameValid) {
                    usedHeldFrame = true;
                    if (heldWebtoonMode) {
                        renderer.RenderWebtoonStrip(heldWebtoonPages, heldWebtoonLayout, heldWebtoonTargetW, heldScrollY, rs, osd, devLost);
                    } else {
                        renderer.RenderSinglePage(heldPage, heldDstW, heldDstH, heldScrollX, heldScrollY, rs, osd, devLost);
                    }
                } else {
                    if (lp.frame || rp.frame) heldFrameValid = false;
                    int lw = 0, lh = 0, rw = 0, rh = 0;
                    auto effSize = [](const mm::PageInput& page, int& w, int& h) {
                        bool odd = ((page.rotation & 1u) != 0);
                        w = odd ? page.srcH : page.srcW;
                        h = odd ? page.srcW : page.srcH;
                    };
                    int lsW = 0, lsH = 0, rsW = 0, rsH = 0;
                    effSize(lp, lsW, lsH);
                    effSize(rp, rsW, rsH);
                    mm::ComputeTwoPageScaledSizes(
                        lsW, lsH, rsW, rsH,
                        renderer.ViewportW(), renderer.ViewportH(),
                        cfg.scaleMode, cfg.twoPageGapPx, userZoom,
                        lw, lh, rw, rh);
                    renderer.RenderTwoPageSpread(lp, rp, lw, lh, rw, rh, cfg.twoPageGapPx, scrollX, scrollY, rs, osd, devLost);
                }
            } else {
                if (pg.frame) heldFrameValid = false;
                renderer.RenderSinglePage(pg, dw, dh, scrollX, scrollY, rs, osd, devLost);
            }
        }

        if (devLost) {
            std::string err;
            if (!renderer.RecreateDevice(err)) {
                mm::LogFmt(mm::LogLevel::Error, "RecreateDevice failed: %s", err.c_str());
            } else {
                dirty = true;
            }
        }
        if (profileStartup) {
            double pNow = mm::GetMonotonicTimeSec();
            bool hasFrameNow = (!doc.pages.empty() && doc.pages[currentPage].frame != nullptr);
            if (!profFirstPresentLogged) {
                profFirstPresentLogged = true;
                mm::LogFmt(mm::LogLevel::Info,
                           "PROF_FRAME first_present=%.2fms hasFrame=%d viewMode=%d",
                           (pNow - profStartSec) * 1000.0, hasFrameNow ? 1 : 0, (int)viewMode);
            }
            if (hasFrameNow && !profFirstImageLogged) {
                profFirstImageLogged = true;
                if (profMeasureUpload) {
                    mm::LogFmt(mm::LogLevel::Info,
                               "PROF_STAGE %-28s delta=%7.2fms total=%7.2fms",
                               "first_page_upload_lanczos",
                               (pNow - profRenderT0) * 1000.0,
                               (pNow - profStartSec) * 1000.0);
                }
                mm::LogFmt(mm::LogLevel::Info,
                           "PROF_FRAME first_image_present=%.2fms page=%d size=%dx%d",
                           (pNow - profStartSec) * 1000.0, currentPage,
                           doc.pages[currentPage].srcW, doc.pages[currentPage].srcH);
            }
        }
        if (smokeTest) {
            smokeFramesPresented++;
            if (smokeHopMode) {
                bool hasFrame = (!doc.pages.empty() && doc.pages[currentPage].frame != nullptr);
                uint32_t cRgb = 0, cornerRgb = 0;
                renderer.GetLastDiagBackBufferRgb(cRgb, cornerRgb);
                if (smokeHopCount == 0 && !hasFrame) {
                    smokeHopStartupFrames++;
                } else if (!hasFrame && !usedHeldFrame && cornerRgb == (cfg.bgColorRgb & 0xFFFFFFu)) {
                    smokeHopGreyFrames++;
                }
                if (now >= smokeHopNextSec) {
                    if (smokeHopCount == 0 && !hasFrame && (now - smokeStartSec) < 3.0) {
                        // Wait for initial frame before starting rapid Shift+Right mash
                    } else if (smokeHopCount < smokeHopLimit) {
                        bool hopped = OpenSiblingContainer(1, false);
                        if (hopped) {
                            smokeHopCount++;
                            if (doc.pages[currentPage].frame != nullptr) smokeHopInstantHits++;
                            else if (heldFrameValid) smokeHopHeldFrames++;
                            else smokeHopGreyFrames++;
                            smokeHopNextSec = now + 0.08; // ~12.5 Shift+Right taps/sec!
                        } else {
                            smokeHopCount = smokeHopLimit;
                            smokeHopNextSec = now + 0.5;
                        }
                    } else {
                        PROCESS_MEMORY_COUNTERS pmc{};
                        K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
                        auto cs = cachePool.GetStats();
                        mm::LogFmt(mm::LogLevel::Info,
                                   "SMOKE_HOP_DONE hops=%d t1Instant=%d held=%d grey=%d startupFrames=%d frames=%d "
                                   "t1MB=%.1f t2MB=%.1f vramMB=%.1f wsMB=%.1f peakWsMB=%.1f "
                                   "aborted=%llu solidBatches=%llu",
                                   smokeHopCount, smokeHopInstantHits, smokeHopHeldFrames, smokeHopGreyFrames,
                                   smokeHopStartupFrames, smokeFramesPresented,
                                   cs.tier1UsedBytes / (1024.0 * 1024.0),
                                   cs.tier2UsedBytes / (1024.0 * 1024.0),
                                   renderer.VramCacheUsedBytes() / (1024.0 * 1024.0),
                                   pmc.WorkingSetSize / (1024.0 * 1024.0),
                                   pmc.PeakWorkingSetSize / (1024.0 * 1024.0),
                                   (unsigned long long)cs.jobsAborted,
                                   (unsigned long long)cs.solidBatchesRun);
                        PostMessageW(hwnd, WM_CLOSE, 0, 0);
                    }
                }
            } else if (smokeThumbsMode) {
                if (smokeThumbsLogged || (now - smokeStartSec) > 8.0 || thumbItems.empty()) {
                    thumbStore.Flush();
                    auto ts = thumbStore.GetStats();
                    mm::LogFmt(mm::LogLevel::Info,
                               "SMOKE_THUMBS_DONE frames=%d items=%zu hits=%d misses=%d commits=%llu elapsed_ms=%.1f",
                               smokeFramesPresented, thumbItems.size(), thumbHits, thumbMisses,
                               (unsigned long long)ts.commits,
                               (now - thumbEnterTimeSec) * 1000.0);
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
            } else {
                bool hasFrame = (!doc.pages.empty() && doc.pages[currentPage].frame != nullptr);
                if (hasFrame) {
                    uint32_t cRgb = 0, cornerRgb = 0;
                    renderer.GetLastDiagBackBufferRgb(cRgb, cornerRgb);
                    mm::LogFmt(mm::LogLevel::Info,
                               "SMOKE_FRAME frames=%d vramTiles=%zu center=%06X corner=%06X",
                               smokeFramesPresented, renderer.VramCachedTileCount(), cRgb, cornerRgb);
                }
                if (doc.pages.empty() || (hasFrame && smokeFramesPresented >= 3) || (now - smokeStartSec) > 3.0) {
                    auto abi = renderer.GetD2DAbiStatus();
                    mm::LogFmt(mm::LogLevel::Info,
                               "SMOKE_DONE frames=%d hasFrame=%d pages=%zu vramTiles=%zu d2dOk=%d (%.1fx%.1f) warp=%d",
                               smokeFramesPresented, hasFrame ? 1 : 0, doc.pages.size(),
                               renderer.VramCachedTileCount(), abi.getSizeOk ? 1 : 0,
                               abi.reportedW, abi.reportedH, renderer.IsUsingWarp() ? 1 : 0);
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
            }
        }
    }
}
