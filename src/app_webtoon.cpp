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
    bool devLost = false;
    if (!app.renderer.Resize(width, height, devLost)) {
        std::string err;
        if (!app.renderer.RecreateDevice(err)) {
            mm::LogFmt(mm::LogLevel::Error, "Resize failed (devLost=%d) and RecreateDevice failed: %s",
                       devLost ? 1 : 0, err.c_str());
            app.ui.pendingResize = true;
            app.ui.pendingResizeW = width;
            app.ui.pendingResizeH = height;
            app.ui.deviceLostPending = true;
            app.ui.nextDeviceRetrySec = mm::GetMonotonicTimeSec() + 0.25;
            return;
        }
        app.ui.deviceLostPending = false;
        app.ui.nextDeviceRetrySec = 0.0;
        if (app.renderer.ViewportW() != width || app.renderer.ViewportH() != height) {
            bool retryLost = false;
            if (!app.renderer.Resize(width, height, retryLost)) {
                mm::LogFmt(mm::LogLevel::Error, "Post-recreate Resize(%dx%d) failed (devLost=%d)",
                           width, height, retryLost ? 1 : 0);
                app.ui.pendingResize = true;
                app.ui.pendingResizeW = width;
                app.ui.pendingResizeH = height;
                app.ui.deviceLostPending = true;
                app.ui.nextDeviceRetrySec = mm::GetMonotonicTimeSec() + 0.25;
                return;
            }
        }
    }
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
void ViewerApp::ClearHeldFrame() {
    held.valid = false;
    held.webtoonMode = false;
    held.twoPageMode = false;
    held.page = mm::PageInput{};
    held.rightPage = mm::PageInput{};
    held.dstW = held.dstH = 0;
    held.leftDstW = held.leftDstH = 0;
    held.rightDstW = held.rightDstH = 0;
    held.gapPx = 0;
    held.webtoonPages.clear();
    held.webtoonLayout.clear();
    held.webtoonTargetW = 0;
}

void ViewerApp::SnapshotHeldFrame() {
    if (viewMode != AppViewMode::ImageView || doc.pages.empty()) return;
    if (webtoonMode) {
        if (doc.webtoonLayout.empty()) return;
        double viewTop = scrollY;
        double viewBot = scrollY + (double)std::max(1, renderer.ViewportH());
        int firstVis = -1, lastVis = -1;
        for (size_t i = 0; i < doc.webtoonLayout.size(); i++) {
            const auto& it = doc.webtoonLayout[i];
            if ((double)(it.yTop + it.scaledH) >= viewTop && (double)it.yTop <= viewBot) {
                if (firstVis < 0) firstVis = (int)i;
                lastVis = (int)i;
            }
        }
        if (firstVis < 0) {
            firstVis = std::clamp(currentPage, 0, (int)doc.webtoonLayout.size() - 1);
            lastVis = firstVis;
        }
        int lo = std::max(0, firstVis - 1);
        int hi = std::min((int)doc.webtoonLayout.size() - 1, lastVis + 1);
        bool anyDecoded = false;
        for (int i = lo; i <= hi; i++) {
            int pIdx = doc.webtoonLayout[i].pageIndex;
            if (pIdx >= 0 && pIdx < (int)doc.pages.size() && doc.pages[pIdx].frame) {
                anyDecoded = true;
                break;
            }
        }
        if (!anyDecoded) return;
        held.valid = true;
        held.webtoonMode = true;
        held.twoPageMode = false;
        held.page = mm::PageInput{};
        held.rightPage = mm::PageInput{};
        held.leftDstW = held.leftDstH = held.rightDstW = held.rightDstH = held.gapPx = 0;
        held.webtoonPages.clear();
        held.webtoonLayout.clear();
        int count = hi - lo + 1;
        held.webtoonPages.reserve((size_t)count);
        held.webtoonLayout.reserve((size_t)count);
        for (int i = lo; i <= hi; i++) {
            auto item = doc.webtoonLayout[i];
            int pIdx = item.pageIndex;
            if (pIdx < 0 || pIdx >= (int)doc.pages.size()) continue;
            int remapped = (int)held.webtoonPages.size();
            held.webtoonPages.push_back(doc.pages[pIdx]);
            item.pageIndex = remapped;
            held.webtoonLayout.push_back(item);
        }
        held.webtoonTargetW = GetWebtoonTargetW();
        held.scrollX = scrollX;
        held.scrollY = scrollY;
    } else if (cfg.twoPageMode != 0) {
        int p1 = -1, p2 = -1, lIdx = -1, rIdx = -1;
        GetCurrentSpreadIndices(p1, p2, lIdx, rIdx);
        mm::PageInput empty;
        mm::PageInput lp = (lIdx >= 0 && lIdx < (int)doc.pages.size()) ? doc.pages[lIdx] : empty;
        mm::PageInput rp = (rIdx >= 0 && rIdx < (int)doc.pages.size()) ? doc.pages[rIdx] : empty;
        if (!lp.frame && !rp.frame) return;
        auto effSize = [](const mm::PageInput& page, int& w, int& h) {
            bool odd = ((page.rotation & 1u) != 0);
            w = odd ? page.srcH : page.srcW;
            h = odd ? page.srcW : page.srcH;
        };
        int lsW = 0, lsH = 0, rsW = 0, rsH = 0, lw = 0, lh = 0, rw = 0, rh = 0;
        effSize(lp, lsW, lsH);
        effSize(rp, rsW, rsH);
        mm::ComputeTwoPageScaledSizes(
            lsW, lsH, rsW, rsH,
            renderer.ViewportW(), renderer.ViewportH(),
            cfg.scaleMode, cfg.twoPageGapPx, userZoom,
            lw, lh, rw, rh);
        held.valid = true;
        held.webtoonMode = false;
        held.twoPageMode = true;
        held.page = std::move(lp);
        held.rightPage = std::move(rp);
        held.dstW = 0;
        held.dstH = 0;
        held.leftDstW = lw;
        held.leftDstH = lh;
        held.rightDstW = rw;
        held.rightDstH = rh;
        held.gapPx = cfg.twoPageGapPx;
        held.scrollX = scrollX;
        held.scrollY = scrollY;
        held.webtoonPages.clear();
        held.webtoonLayout.clear();
        held.webtoonTargetW = 0;
    } else {
        if (currentPage < 0 || currentPage >= (int)doc.pages.size()) return;
        if (!doc.pages[currentPage].frame) return;
        held.valid = true;
        held.webtoonMode = false;
        held.twoPageMode = false;
        held.page = doc.pages[currentPage];
        held.rightPage = mm::PageInput{};
        held.leftDstW = held.leftDstH = held.rightDstW = held.rightDstH = held.gapPx = 0;
        GetCurrentScaledSize(held.dstW, held.dstH);
        held.scrollX = scrollX;
        held.scrollY = scrollY;
        held.webtoonPages.clear();
        held.webtoonLayout.clear();
        held.webtoonTargetW = 0;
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
    thumb.scroller.SetParams(tp);

    // Separate controller D-Pad scroll profile (independent from keyboard/mouse!)
    mm::ScrollPhysicsParams pp;
    pp.curveMode = mm::ScrollCurveMode::SmoothDamped;
    pp.dampTauSec = 0.068;
    pp.smoothScroll = true;
    pp.initialSpeedPxPerSec = 0.0;
    pp.accelPxPerSec2 = cfg.padDpadAccel;
    pp.maxSpeedPxPerSec = cfg.padDpadMaxSpeed;
    pp.initialRepeatDtSec = 0.11; // Matches kRepeatPeriodSec in gamepad.cpp (no initial surge)
    pad.scroller.SetParams(pp);
}

void ViewerApp::CancelAllScrolls() {
    scroller.Cancel();
    pad.scroller.Cancel();
    pad.stickVelX = 0.0;
    pad.stickVelY = 0.0;
    pad.stickMoving = false;
    pad.dpadScrollActive = false;
}

void ViewerApp::FlashOsd(const std::wstring& msg, double sec) {
    overlay.osdFlashText = msg;
    overlay.osdFlashUntilSec = mm::GetMonotonicTimeSec() + sec;
    dirty = true;
}

void ViewerApp::QueuePage(int idx, int priority, bool speculative) {
    if (idx < 0 || idx >= (int)doc.pages.size()) return;
    if (doc.pages[idx].frame || doc.pages[idx].decodeFailed) return;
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
            // Prefetch all remaining webtoon pages once per doc/mode activation so scrubber % settles
            // (subsequent scroll ticks only inspect a bounded speculative window around the viewport).
            int nPages = (int)doc.pages.size();
            if (!doc.webtoonFullPrefetchQueued) {
                for (int d = 1; d < nPages; d++) {
                    int fwd = anchorHi + 3 + d;
                    int bwd = anchorLo - 1 - d;
                    if (fwd < nPages) QueuePage(fwd, mm::kPrioCurrentPrefetch + 10 + d, true);
                    if (bwd >= 0) QueuePage(bwd, mm::kPrioCurrentPrefetch + 12 + d, true);
                }
                doc.webtoonFullPrefetchQueued = true;
            } else {
                for (int d = 1; d <= 13; d++) {
                    int fwd = anchorHi + 3 + d;
                    if (fwd < nPages) QueuePage(fwd, mm::kPrioCurrentPrefetch + 10 + d, true);
                }
                for (int d = 1; d <= 3; d++) {
                    int bwd = anchorLo - 1 - d;
                    if (bwd >= 0) QueuePage(bwd, mm::kPrioCurrentPrefetch + 12 + d, true);
                }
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
    int anchorIdx = -1;
    double anchorFrac = 0.0;
    if (anchorScroll && !doc.webtoonLayout.empty()) {
        for (const auto& it : doc.webtoonLayout) {
            if (scrollY < (double)(it.yTop + it.scaledH + cfg.webtoonGapPx) ||
                it.pageIndex == doc.webtoonLayout.back().pageIndex) {
                anchorIdx = it.pageIndex;
                double denom = std::max(1.0, (double)it.scaledH);
                anchorFrac = std::clamp((scrollY - (double)it.yTop) / denom, 0.0, 1.0);
                break;
            }
        }
    }
    int64_t newTotal = mm::ComputeWebtoonLayout(doc.pages, GetWebtoonTargetW(), cfg.webtoonGapPx, 1.4, doc.webtoonLayout);
    doc.totalStripH = newTotal;
    if (anchorScroll && anchorIdx >= 0) {
        for (const auto& it : doc.webtoonLayout) {
            if (it.pageIndex == anchorIdx) {
                scrollY = (double)it.yTop + anchorFrac * (double)it.scaledH;
                break;
            }
        }
    }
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
            doc.pages[m.pageIndex].decodeFailed = true;
            bool isEnc = (doc.isArchive && m.pageIndex < (int)doc.arcEntries.size() && doc.arcEntries[m.pageIndex].encrypted);
            if (m.pageIndex == currentPage) {
                if (isEnc) {
                    FlashOsd(L"Password-protected archive (unsupported)", 3.0);
                } else {
                    std::wstring msg = L"Decode failed";
                    if (!m.err.empty()) {
                        std::wstring we = mm::Utf8ToWide(m.err);
                        if (we.size() > 64) we = we.substr(0, 61) + L"...";
                        msg += L": " + we;
                    }
                    FlashOsd(msg, 3.2);
                }
            }
            mm::LogFmt(mm::LogLevel::Warn, "Decode failed page=%d enc=%d err=%s", m.pageIndex, isEnc ? 1 : 0, m.err.c_str());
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
            ClearHeldFrame();
        }

        // Optional auto-detect Webtoon Mode on first decoded page
        if (!webtoonMode && !webtoonAutoTriggered && m.pageIndex == currentPage &&
            cfg.autoWebtoonRatio > 0.1f && p.srcW > 0 &&
            ((float)p.srcH / (float)p.srcW) >= cfg.autoWebtoonRatio) {
            webtoonMode = true;
            webtoonAutoTriggered = true;
            doc.webtoonFullPrefetchQueued = false;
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
        maxX = std::max(0.0, (double)GetWebtoonTargetW() - (double)vw);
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
    const int zonePx = std::max(64, (int)std::lround(64.0f * renderer.DpiScale()));
    if (cfg.scrubBarEdge == 1) return my >= vh - zonePx;
    if (cfg.scrubBarEdge == 2) return mx <= zonePx;
    if (cfg.scrubBarEdge == 3) return mx >= vw - zonePx;
    return false;
}

bool ViewerApp::HitTestScrubBar(int mx, int my, double& outFrac, int& outPage, bool clampToTrack) const {
    outFrac = 0.0;
    outPage = 0;
    if (cfg.scrubBarEdge == 0 || viewMode != AppViewMode::ImageView || doc.pages.empty()) return false;
    auto r = mm::ComputeScrubBarRects(renderer.ViewportW(), renderer.ViewportH(), cfg.scrubBarEdge, renderer.DpiScale());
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
    overlay.scrubHoverPct = frac;
    overlay.scrubHoverPage = page;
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
        if (doc.pages[currentPage].frame) ClearHeldFrame();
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
    st.visible = overlay.scrubVisible || overlay.scrubDragging;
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
    st.hovering = overlay.scrubHovering;
    st.hoverPage = overlay.scrubHoverPage;
    st.hoverPct = overlay.scrubHoverPct;
    st.dragging = overlay.scrubDragging;
    if (overlay.scrubHovering || overlay.scrubDragging) {
        st.tooltipText = FormatScrubTooltip(overlay.scrubHoverPage >= 0 ? overlay.scrubHoverPage : currentPage,
                                            overlay.scrubDragging ? (webtoonMode ? st.webtoonPct : overlay.scrubHoverPct) : overlay.scrubHoverPct);
    }
    return st;
}

void ViewerApp::ToggleWebtoonMode() {
    webtoonMode = !webtoonMode;
    webtoonManualMode = webtoonMode;
    webtoonAutoTriggered = true;
    CancelAllScrolls();
    if (webtoonMode) {
        doc.webtoonFullPrefetchQueued = false;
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
        int disp = (thumb.selected >= 0) ? (thumb.selected + 1) : (thumb.lastVisited >= 0 ? (thumb.lastVisited + 1) : 0);
        std::wstring label = thumb.favoritesView ? L"Favorites" : mm::app::GetLeafNameW(thumb.folderPath);
        std::swprintf(buf, 512, L"[Thumbs %d/%zu] %s  -  MangaMeeyaX64",
                      thumb.items.empty() ? 0 : disp, thumb.items.size(),
                      label.c_str());
    } else if (viewMode == AppViewMode::ArchiveThumbs) {
        int disp = (thumb.selected >= 0) ? (thumb.selected + 1) : (thumb.lastVisited >= 0 ? (thumb.lastVisited + 1) : 0);
        std::swprintf(buf, 512, L"[Pages %d/%zu] %s  -  MangaMeeyaX64",
                      thumb.items.empty() ? 0 : disp, thumb.items.size(),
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
    if (nowSec < overlay.osdFlashUntilSec && !overlay.osdFlashText.empty()) {
        return overlay.osdFlashText;
    }
    // Keep thumbnail rows clean & unobstructed (counts live in the window title bar)
    if (viewMode == AppViewMode::FolderThumbs || viewMode == AppViewMode::ArchiveThumbs) {
        return L"";
    }
    if (doc.pages.empty()) return L"Drop an archive or folder to open";
    if (cfg.showOsd == 0 || nowSec >= overlay.archiveOsdUntilSec) return L"";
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

void ViewerApp::ResetAnimTrack(int slot) {
    if (slot < 0 || slot >= AnimState::kMaxTracks) return;
    AnimState::Track& tr = anim.tracks[slot];
    tr.pageKey = 0;
    tr.pageIndex = -1;
    tr.frameIdx = 0;
    tr.nextFrameSec = 0.0;
    tr.stream.reset();
    tr.webmStream.reset();
    tr.streamFrame = mm::DecodedFrame{};
    tr.streamSerial = 0;
    tr.streamFailed = false;
    renderer.ClearAnimSlot(slot);
}

void ViewerApp::ResetAllAnimTracks() {
    for (int i = 0; i < AnimState::kMaxTracks; i++) ResetAnimTrack(i);
}

void ViewerApp::BeginModalAnim() {
    anim.modalDepth++;
    pad.modalLastTickSec = 0.0;
    pad.modalNavUsedDpad = false;
    pad.modalWheelAccum = 0.0;
    if (anim.modalDepth == 1 && hwnd) {
        SetTimer(hwnd, kAnimModalTimerId, 16, nullptr);
    }
}

void ViewerApp::EndModalAnim() {
    if (anim.modalDepth > 0) anim.modalDepth--;
    pad.modalLastTickSec = 0.0;
    pad.modalNavUsedDpad = false;
    pad.modalWheelAccum = 0.0;
    if (anim.modalDepth == 0 && hwnd) {
        KillTimer(hwnd, kAnimModalTimerId);
    }
}

static bool IsPageAnimated(const mm::PageInput& pg) {
    if (!pg.frame) return false;
    return (pg.frame->animWebpBytes != nullptr) ||
           (pg.frame->animWebmBytes != nullptr) ||
           (pg.frame->anim && pg.frame->anim->delaysMs.size() >= 2);
}

double ViewerApp::AnimNextWaitMs(double nowSec) const {
    if (viewMode != AppViewMode::ImageView || doc.pages.empty()) return 0.0;
    double best = 0.0;
    for (int s = 0; s < AnimState::kMaxTracks; s++) {
        const AnimState::Track& tr = anim.tracks[s];
        if (tr.streamFailed || tr.pageKey == 0 || tr.pageIndex < 0 || tr.pageIndex >= (int)doc.pages.size()) continue;
        const auto& pg = doc.pages[tr.pageIndex];
        if (pg.pageKey != tr.pageKey || !IsPageAnimated(pg)) continue;
        double w = (tr.nextFrameSec <= 0.0) ? 1.0 : std::max(1.0, (tr.nextFrameSec - nowSec) * 1000.0);
        if (best <= 0.0 || w < best) best = w;
    }
    return best;
}

void ViewerApp::StepAnimations(double now) {
    if (viewMode != AppViewMode::ImageView || doc.pages.empty()) return;

    auto stepOne = [&](int slot, int pageIdx) {
        AnimState::Track& tr = anim.tracks[slot];
        if (pageIdx < 0 || pageIdx >= (int)doc.pages.size()) {
            if (tr.pageKey != 0 || tr.stream || tr.webmStream) ResetAnimTrack(slot);
            return;
        }
        auto& pg = doc.pages[pageIdx];
        if (pg.frame && pg.frame->animWebmBytes) {
            if (tr.pageKey == pg.pageKey && tr.streamFailed) {
                tr.pageIndex = pageIdx;
                return;
            }
            if (tr.pageKey != pg.pageKey || !tr.webmStream) {
                ResetAnimTrack(slot);
                int sw = 0, sh = 0;
                std::string sErr;
                tr.webmStream = mm::WebmAnimStream::Create(pg.frame->animWebmBytes, sw, sh, sErr);
                tr.pageKey = pg.pageKey;
                tr.pageIndex = pageIdx;
                if (tr.webmStream) {
                    int d0 = 33;
                    if (tr.webmStream->NextFrame(tr.streamFrame, d0)) {
                        tr.streamSerial = 1;
                        tr.nextFrameSec = now + (double)std::max(10, d0) / 1000.0;
                        pg.animFrameIdx = tr.streamSerial;
                        dirty = true;
                    } else {
                        tr.webmStream.reset();
                        tr.streamFailed = true;
                        tr.nextFrameSec = 0.0;
                        mm::LogFmt(mm::LogLevel::Warn, "WebmAnimStream first frame failed: %s", sErr.c_str());
                    }
                } else {
                    tr.streamFailed = true;
                    tr.nextFrameSec = 0.0;
                    mm::LogFmt(mm::LogLevel::Warn, "WebmAnimStream::Create failed: %s", sErr.c_str());
                }
            } else if (now >= tr.nextFrameSec) {
                int d = 33;
                if (tr.webmStream->NextFrame(tr.streamFrame, d)) {
                    tr.streamSerial++;
                    tr.pageIndex = pageIdx;
                    pg.animFrameIdx = tr.streamSerial;
                    tr.nextFrameSec = now + (double)std::max(10, d) / 1000.0;
                    dirty = true;
                } else {
                    tr.webmStream.reset();
                    tr.streamFailed = true;
                    tr.nextFrameSec = 0.0;
                }
            } else {
                tr.pageIndex = pageIdx;
            }
        } else if (pg.frame && pg.frame->animWebpBytes) {
            if (tr.pageKey == pg.pageKey && tr.streamFailed) {
                tr.pageIndex = pageIdx;
                return;
            }
            if (tr.pageKey != pg.pageKey || !tr.stream) {
                ResetAnimTrack(slot);
                int sw = 0, sh = 0, fc = 0;
                std::string sErr;
                tr.stream = mm::WebpAnimStream::Create(pg.frame->animWebpBytes, sw, sh, fc, sErr);
                tr.pageKey = pg.pageKey;
                tr.pageIndex = pageIdx;
                if (tr.stream) {
                    int d0 = 100;
                    if (tr.stream->NextFrame(tr.streamFrame, d0)) {
                        tr.streamSerial = 1;
                        tr.nextFrameSec = now + (double)std::max(10, d0) / 1000.0;
                        pg.animFrameIdx = tr.streamSerial;
                        dirty = true;
                    } else {
                        tr.stream.reset();
                        tr.streamFailed = true;
                        tr.nextFrameSec = 0.0;
                        mm::LogFmt(mm::LogLevel::Warn, "WebpAnimStream first frame failed: %s", sErr.c_str());
                    }
                } else {
                    tr.streamFailed = true;
                    tr.nextFrameSec = 0.0;
                    mm::LogFmt(mm::LogLevel::Warn, "WebpAnimStream::Create failed: %s", sErr.c_str());
                }
            } else if (now >= tr.nextFrameSec) {
                int d = 100;
                if (tr.stream->NextFrame(tr.streamFrame, d)) {
                    tr.streamSerial++;
                    tr.pageIndex = pageIdx;
                    pg.animFrameIdx = tr.streamSerial;
                    tr.nextFrameSec = now + (double)std::max(10, d) / 1000.0;
                    dirty = true;
                } else {
                    tr.stream.reset();
                    tr.streamFailed = true;
                    tr.nextFrameSec = 0.0;
                }
            } else {
                tr.pageIndex = pageIdx;
            }
        } else if (pg.frame && pg.frame->anim && pg.frame->anim->delaysMs.size() >= 2) {
            if (tr.stream || tr.webmStream) {
                tr.stream.reset();
                tr.webmStream.reset();
                tr.streamFrame = mm::DecodedFrame{};
                tr.streamSerial = 0;
            }
            const auto& delays = pg.frame->anim->delaysMs;
            int totalFrames = (int)delays.size();
            if (tr.pageKey != pg.pageKey) {
                tr.pageKey = pg.pageKey;
                tr.pageIndex = pageIdx;
                tr.frameIdx = 0;
                pg.animFrameIdx = 0;
                tr.nextFrameSec = now + (double)std::max(10, delays[0]) / 1000.0;
                dirty = true;
            } else if (now >= tr.nextFrameSec) {
                int steps = 0;
                while (now >= tr.nextFrameSec && steps < 4) {
                    tr.frameIdx = (tr.frameIdx + 1) % totalFrames;
                    tr.nextFrameSec += (double)std::max(10, delays[(size_t)tr.frameIdx]) / 1000.0;
                    steps++;
                }
                if (now >= tr.nextFrameSec) {
                    tr.nextFrameSec = now + (double)std::max(10, delays[(size_t)tr.frameIdx]) / 1000.0;
                }
                tr.pageIndex = pageIdx;
                pg.animFrameIdx = tr.frameIdx;
                dirty = true;
            } else {
                tr.pageIndex = pageIdx;
            }
        } else if (tr.pageKey != 0 || tr.stream || tr.webmStream) {
            ResetAnimTrack(slot);
            pg.animFrameIdx = 0;
        }
    };

    if (webtoonMode) {
        int visPages[AnimState::kMaxTracks]{};
        int visCount = 0;
        double viewTop = std::floor(scrollY);
        double viewBot = viewTop + (double)std::max(1, renderer.ViewportH());
        for (const auto& item : doc.webtoonLayout) {
            if (item.pageIndex < 0 || item.pageIndex >= (int)doc.pages.size()) continue;
            double py0 = (double)item.yTop;
            double py1 = (double)(item.yTop + item.scaledH);
            if (py1 < viewTop - 32.0 || py0 > viewBot + 32.0) continue;
            if (!IsPageAnimated(doc.pages[item.pageIndex])) continue;
            if (visCount < AnimState::kMaxTracks) visPages[visCount++] = item.pageIndex;
        }

        // Release any track whose page scrolled out of the visible viewport (zero off-screen decoders!).
        bool slotUsed[AnimState::kMaxTracks]{};
        int pageAssignedSlot[AnimState::kMaxTracks];
        for (int i = 0; i < visCount; i++) pageAssignedSlot[i] = -1;
        for (int s = 0; s < AnimState::kMaxTracks; s++) {
            if (anim.tracks[s].pageKey == 0) continue;
            int found = -1;
            for (int i = 0; i < visCount; i++) {
                if (doc.pages[visPages[i]].pageKey == anim.tracks[s].pageKey) {
                    found = i;
                    break;
                }
            }
            if (found >= 0) {
                slotUsed[s] = true;
                pageAssignedSlot[found] = s;
            } else {
                ResetAnimTrack(s);
            }
        }
        // Assign free slots to newly visible animated pages and step every active visible slot.
        for (int i = 0; i < visCount; i++) {
            int s = pageAssignedSlot[i];
            if (s < 0) {
                for (int fs = 0; fs < AnimState::kMaxTracks; fs++) {
                    if (!slotUsed[fs]) {
                        s = fs;
                        slotUsed[fs] = true;
                        break;
                    }
                }
            }
            if (s >= 0) stepOne(s, visPages[i]);
        }
        return;
    }

    if (cfg.twoPageMode != 0) {
        int p1 = -1, p2 = -1, lIdx = -1, rIdx = -1;
        GetCurrentSpreadIndices(p1, p2, lIdx, rIdx);
        stepOne(0, lIdx);
        stepOne(1, rIdx);
        for (int s = 2; s < AnimState::kMaxTracks; s++) {
            if (anim.tracks[s].pageKey != 0 || anim.tracks[s].stream || anim.tracks[s].webmStream) ResetAnimTrack(s);
        }
    } else {
        stepOne(0, currentPage);
        for (int s = 1; s < AnimState::kMaxTracks; s++) {
            if (anim.tracks[s].pageKey != 0 || anim.tracks[s].stream || anim.tracks[s].webmStream) ResetAnimTrack(s);
        }
    }
}

namespace {
// Temporarily attaches active visible animation stream pointers & GPU slot IDs without copying doc.pages.
struct ScopedWebtoonAnimPatches {
    struct Saved {
        int pageIdx = -1;
        const mm::DecodedFrame* origOverride = nullptr;
        int origFrameIdx = 0;
        int origSlotIdx = -1;
    };
    std::vector<mm::PageInput>& pages;
    Saved saved[ViewerApp::AnimState::kMaxTracks];
    int count = 0;

    ScopedWebtoonAnimPatches(std::vector<mm::PageInput>& pgs, const ViewerApp::AnimState::Track tracks[ViewerApp::AnimState::kMaxTracks])
        : pages(pgs)
    {
        for (int s = 0; s < ViewerApp::AnimState::kMaxTracks; s++) {
            const auto& tr = tracks[s];
            if (tr.pageKey == 0 || tr.pageIndex < 0 || tr.pageIndex >= (int)pages.size()) continue;
            auto& pg = pages[tr.pageIndex];
            if (pg.pageKey != tr.pageKey) continue;
            saved[count++] = { tr.pageIndex, pg.animFrameOverride, pg.animFrameIdx, pg.animSlotIdx };
            pg.animSlotIdx = s;
            if ((tr.stream || tr.webmStream) && !tr.streamFrame.bgra.empty()) {
                pg.animFrameOverride = &tr.streamFrame;
                pg.animFrameIdx = tr.streamSerial;
            }
        }
    }
    ~ScopedWebtoonAnimPatches() {
        for (int i = count - 1; i >= 0; i--) {
            auto& pg = pages[saved[i].pageIdx];
            pg.animFrameOverride = saved[i].origOverride;
            pg.animFrameIdx = saved[i].origFrameIdx;
            pg.animSlotIdx = saved[i].origSlotIdx;
        }
    }
};
} // namespace

void ViewerApp::RenderImageViewScene(
    const mm::RenderSettings& rs,
    const std::wstring& osd,
    bool& devLost,
    bool allowHeldFrame,
    bool& outUsedHeldFrame)
{
    mm::ZoomLensState lens{};
    lens.active = (ui.lensActive && ui.lensInsideClient &&
                   viewMode == AppViewMode::ImageView && !ui.inMenuLoop && !doc.pages.empty());
    lens.cursorX = ui.lensCursorX;
    lens.cursorY = ui.lensCursorY;
    lens.diameterPx = (float)cfg.lensSizePx;
    lens.zoom = cfg.lensZoom;
    renderer.SetZoomLensState(lens);

    outUsedHeldFrame = false;
    auto renderHeld = [&]() {
        outUsedHeldFrame = true;
        if (held.webtoonMode) {
            renderer.RenderWebtoonStrip(held.webtoonPages, held.webtoonLayout, held.webtoonTargetW, held.scrollY, rs, osd, devLost, held.scrollX);
        } else if (held.twoPageMode) {
            renderer.RenderTwoPageSpread(held.page, held.rightPage, held.leftDstW, held.leftDstH, held.rightDstW, held.rightDstH, held.gapPx, held.scrollX, held.scrollY, rs, osd, devLost);
        } else {
            renderer.RenderSinglePage(held.page, held.dstW, held.dstH, held.scrollX, held.scrollY, rs, osd, devLost);
        }
    };
    auto applyOverride = [&](int slot, mm::PageInput& outPg) {
        const AnimState::Track& tr = anim.tracks[(slot == 1) ? 1 : 0];
        if ((tr.stream || tr.webmStream) && tr.pageKey == outPg.pageKey && !tr.streamFrame.bgra.empty()) {
            outPg.animFrameOverride = &tr.streamFrame;
            outPg.animFrameIdx = tr.streamSerial;
        }
    };

    if (webtoonMode) {
        bool anyCurrent = false;
        if (allowHeldFrame) {
            for (const auto& p : doc.pages) {
                if (p.frame) { anyCurrent = true; break; }
            }
        }
        if (allowHeldFrame && !anyCurrent && held.valid) {
            renderHeld();
        } else {
            if (allowHeldFrame && anyCurrent) ClearHeldFrame();
            ScopedWebtoonAnimPatches patches(doc.pages, anim.tracks);
            renderer.RenderWebtoonStrip(doc.pages, doc.webtoonLayout, GetWebtoonTargetW(), scrollY, rs, osd, devLost, scrollX);
        }
        return;
    }

    int dw = 0, dh = 0;
    GetCurrentScaledSize(dw, dh);
    mm::PageInput empty;
    const mm::PageInput& pg = (currentPage >= 0 && currentPage < (int)doc.pages.size()) ? doc.pages[currentPage] : empty;
    if (allowHeldFrame && !pg.frame && held.valid) {
        renderHeld();
        return;
    }
    if (cfg.twoPageMode != 0) {
        int p1 = -1, p2 = -1, lIdx = -1, rIdx = -1;
        GetCurrentSpreadIndices(p1, p2, lIdx, rIdx);
        mm::PageInput lp = (lIdx >= 0) ? doc.pages[lIdx] : empty;
        mm::PageInput rp = (rIdx >= 0) ? doc.pages[rIdx] : empty;
        if (allowHeldFrame && !lp.frame && !rp.frame && held.valid) {
            renderHeld();
            return;
        }
        if (allowHeldFrame && (lp.frame || rp.frame)) ClearHeldFrame();
        applyOverride(0, lp);
        applyOverride(1, rp);
        auto effSize = [](const mm::PageInput& page, int& w, int& h) {
            bool odd = ((page.rotation & 1u) != 0);
            w = odd ? page.srcH : page.srcW;
            h = odd ? page.srcW : page.srcH;
        };
        int lsW = 0, lsH = 0, rsW = 0, rsH = 0, lw = 0, lh = 0, rw = 0, rh = 0;
        effSize(lp, lsW, lsH);
        effSize(rp, rsW, rsH);
        mm::ComputeTwoPageScaledSizes(
            lsW, lsH, rsW, rsH,
            renderer.ViewportW(), renderer.ViewportH(),
            cfg.scaleMode, cfg.twoPageGapPx, userZoom,
            lw, lh, rw, rh);
        renderer.RenderTwoPageSpread(lp, rp, lw, lh, rw, rh, cfg.twoPageGapPx, scrollX, scrollY, rs, osd, devLost);
        return;
    }
    if (allowHeldFrame && pg.frame) ClearHeldFrame();
    mm::PageInput renderPg = pg;
    applyOverride(0, renderPg);
    renderer.RenderSinglePage(renderPg, dw, dh, scrollX, scrollY, rs, osd, devLost);
}

void ViewerApp::RenderCurrentFrameOnly(double nowSec) {
    if (anim.inModalRender || viewMode != AppViewMode::ImageView || doc.pages.empty()) return;
    if (!renderer.IsInitialized()) return;
    anim.inModalRender = true;
    dirty = false;

    mm::RenderSettings rs;
    rs.linearLightLanczos = (cfg.linearLightLanczos != 0);
    rs.antiRinging = cfg.antiRinging;
    rs.bgColorRgb = cfg.bgColorRgb;
    rs.interactiveZoom = interactiveZoom;
    rs.vramBudgetBytes = (size_t)cfg.cacheVramMB * 1024ULL * 1024ULL;
    rs.osdFontSize = cfg.osdFontSize;

    std::wstring osd = BuildOsdText(nowSec);
    overlay.osdWasVisible = !osd.empty();
    renderer.SetScrubBarState(BuildScrubBarState());
    bool devLost = false;
    bool usedHeld = false;
    RenderImageViewScene(rs, osd, devLost, false, usedHeld);

    if (devLost) {
        std::string err;
        if (renderer.RecreateDevice(err)) dirty = true;
    }
    anim.inModalRender = false;
}

// 6. Frame Loop, Physics Stepping & Rendering
void ViewerApp::FrameTick() {
    double now = mm::GetMonotonicTimeSec();
    double frameDt = std::clamp(now - lastLoopTimeSec, 0.0, 0.05);
    lastLoopTimeSec = now;

    // Apply coalesced WM_SIZE once per tick (deferred until WM_EXITSIZEMOVE while dragging borders).
    if (ui.pendingResize && !ui.inSizeMove && now >= ui.nextDeviceRetrySec) {
        int rw = ui.pendingResizeW;
        int rh = ui.pendingResizeH;
        ui.pendingResize = false;
        mm::app::HandleWindowResize(*this, rw, rh);
    }
    if (ui.deviceLostPending && !ui.pendingResize && now >= ui.nextDeviceRetrySec) {
        std::string err;
        if (renderer.RecreateDevice(err)) {
            ui.deviceLostPending = false;
            ui.nextDeviceRetrySec = 0.0;
            dirty = true;
        } else {
            mm::LogFmt(mm::LogLevel::Error, "Deferred RecreateDevice failed: %s", err.c_str());
            ui.nextDeviceRetrySec = now + 0.25;
        }
    }

    DrainCompletedSizes();
    DrainCompletedDecodes();
    DrainCompletedThumbs();
    if (pendingPreloadSiblings) {
        if (doc.gen != pendingPreloadDocGen) {
            pendingPreloadSiblings.reset();
            pendingPreloadDocGen = 0;
        } else {
            bool gotSibs = false;
            std::wstring ps, ns;
            bool finished = false;
            {
                std::lock_guard<std::mutex> lock(pendingPreloadSiblings->mtx);
                if (pendingPreloadSiblings->siblingsReady) {
                    ps = pendingPreloadSiblings->prevSiblingPath;
                    ns = pendingPreloadSiblings->nextSiblingPath;
                    gotSibs = true;
                }
                finished = pendingPreloadSiblings->done;
            }
            if (gotSibs) {
                if (doc.prevSiblingPath.empty()) doc.prevSiblingPath = std::move(ps);
                if (doc.nextSiblingPath.empty()) doc.nextSiblingPath = std::move(ns);
                pendingPreloadSiblings.reset();
                pendingPreloadDocGen = 0;
                SchedulePrefetch();
            } else if (finished) {
                pendingPreloadSiblings.reset();
                pendingPreloadDocGen = 0;
            }
        }
    }
    if (viewMode != AppViewMode::ImageView && search.barOpen) {
        if (search.refilterPending && now >= search.nextRefilterSec) {
            ApplySearchFilter(false);
            search.nextRefilterSec = now + 0.12;
        } else if (!search.query.empty()) {
            EnsureVisibleSearchThumbsLoaded();
        }
    }

    UpdateGamepad(now, frameDt);

    if (viewMode == AppViewMode::ImageView && pad.scroller.IsActive()) {
        auto pr = pad.scroller.Tick(now);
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
        if (thumb.scroller.IsActive()) {
            auto r = thumb.scroller.Tick(now);
            thumb.scrollY += r.dy;
            ClampThumbScroll();
            int vs = 0, ve = 0;
            GetVisibleThumbRange(vs, ve);
            int focusIdx = (thumb.selected >= 0) ? thumb.selected : thumb.lastVisited;
            if (vs != thumb.lastVisStart || ve != thumb.lastVisEnd || focusIdx != thumb.lastFocusIdx) {
                thumbPool.Reprioritize(thumb.viewGen, vs, ve);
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
    StepAnimations(now);

    // Trigger exactly ONE redraw the instant an active OSD/banner timer expires (fixes frozen toasts!)
    std::wstring osdNow = BuildOsdText(now);
    bool osdNowVisible = !osdNow.empty();
    if (overlay.osdWasVisible && !osdNowVisible) {
        dirty = true;
    }

    if (dirty || diag.smokeTest) {
        dirty = false;
        overlay.osdWasVisible = osdNowVisible;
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
                              (cfg.imageSidebarMode == 1 && (overlay.imgScrollBarReveal || overlay.imgScrollBarDrag))));
            renderer.SetImageScrollbarState(imgSbVis, imgTotalH, scrollY, overlay.imgScrollBarHover, overlay.imgScrollBarDrag);
        }
        bool profMeasureUpload = (diag.profileStartup && !diag.profFirstImageLogged && viewMode == AppViewMode::ImageView &&
                                  !doc.pages.empty() && doc.pages[currentPage].frame != nullptr);
        double profRenderT0 = profMeasureUpload ? mm::GetMonotonicTimeSec() : 0.0;
        if (viewMode != AppViewMode::ImageView) {
            renderer.SetThumbScrollbarState(thumb.scrollBarHover, thumb.scrollBarDrag);
            mm::ThumbSearchBarState sbs;
            if (search.barOpen) {
                sbs.visible = true;
                sbs.subfolders = search.subfolders;
                sbs.hoverClear = search.clearHover;
                sbs.hoverSubfolders = search.subHover;
                size_t liveCrawled = search.crawledSubItems.size() -
                                     std::min(search.crawledTombstoneCount, search.crawledSubItems.size());
                size_t totalBase = search.allItems.size() + (search.subfolders ? liveCrawled : 0);
                wchar_t cbuf[96]{};
                if (search.subfolders && search.crawlStarted && !search.crawlComplete) {
                    swprintf_s(cbuf, L"%zu / %zu...", thumb.items.size(), totalBase);
                } else {
                    swprintf_s(cbuf, L"%zu / %zu", thumb.items.size(), totalBase);
                }
                sbs.countText = cbuf;
                if (thumb.items.empty() && !search.query.empty()) {
                    sbs.emptyMessage = L"No matches for \"" + search.query + L"\" \u2014 press Esc to clear.";
                }
            }
            renderer.SetThumbSearchBarState(sbs);
            renderer.RenderThumbnailGrid(thumb.cells, thumb.layout, thumb.scrollY, rs, osd, devLost);
        } else {
            RenderImageViewScene(rs, osd, devLost, true, usedHeldFrame);
            // Keep currentPage synced with viewport center during free scrolling
            // (skip when StepPage just jumped to yTop[target] so short <vh/2 pages don't trap Left!).
            if (webtoonMode && !usedHeldFrame && !webtoonPageLockedToStep) {
                int64_t midY = (int64_t)scrollY + renderer.ViewportH() / 2;
                for (const auto& it : doc.webtoonLayout) {
                    if (midY >= it.yTop && midY < it.yTop + it.scaledH) {
                        currentPage = it.pageIndex;
                        break;
                    }
                }
            }
        }

        if (devLost) {
            if (now >= ui.nextDeviceRetrySec) {
                std::string err;
                if (!renderer.RecreateDevice(err)) {
                    mm::LogFmt(mm::LogLevel::Error, "RecreateDevice failed: %s", err.c_str());
                    ui.deviceLostPending = true;
                    ui.nextDeviceRetrySec = now + 0.25;
                } else {
                    ui.deviceLostPending = false;
                    ui.nextDeviceRetrySec = 0.0;
                    dirty = true;
                }
            } else {
                ui.deviceLostPending = true;
                ui.nextDeviceRetrySec = now + 0.25;
            }
        }
        if (diag.profileStartup) {
            double pNow = mm::GetMonotonicTimeSec();
            bool hasFrameNow = (!doc.pages.empty() && doc.pages[currentPage].frame != nullptr);
            if (!diag.profFirstPresentLogged) {
                diag.profFirstPresentLogged = true;
                mm::LogFmt(mm::LogLevel::Info,
                           "PROF_FRAME first_present=%.2fms hasFrame=%d viewMode=%d",
                           (pNow - diag.profStartSec) * 1000.0, hasFrameNow ? 1 : 0, (int)viewMode);
            }
            if (hasFrameNow && !diag.profFirstImageLogged) {
                diag.profFirstImageLogged = true;
                if (profMeasureUpload) {
                    mm::LogFmt(mm::LogLevel::Info,
                               "PROF_STAGE %-28s delta=%7.2fms total=%7.2fms",
                               "first_page_upload_lanczos",
                               (pNow - profRenderT0) * 1000.0,
                               (pNow - diag.profStartSec) * 1000.0);
                }
                mm::LogFmt(mm::LogLevel::Info,
                           "PROF_FRAME first_image_present=%.2fms page=%d size=%dx%d",
                           (pNow - diag.profStartSec) * 1000.0, currentPage,
                           doc.pages[currentPage].srcW, doc.pages[currentPage].srcH);
            }
        }
        if (diag.smokeTest) {
            diag.smokeFramesPresented++;
            if (diag.smokeHopMode) {
                bool hasFrame = (!doc.pages.empty() && doc.pages[currentPage].frame != nullptr);
                uint32_t cRgb = 0, cornerRgb = 0;
                renderer.GetLastDiagBackBufferRgb(cRgb, cornerRgb);
                if (diag.smokeHopCount == 0 && !hasFrame) {
                    diag.smokeHopStartupFrames++;
                } else if (!hasFrame && !usedHeldFrame && cornerRgb == (cfg.bgColorRgb & 0xFFFFFFu)) {
                    diag.smokeHopGreyFrames++;
                }
                if (now >= diag.smokeHopNextSec) {
                    if (diag.smokeHopCount == 0 && !hasFrame && (now - diag.smokeStartSec) < 3.0) {
                        // Wait for initial frame before starting rapid Shift+Right mash
                    } else if (diag.smokeHopCount < diag.smokeHopLimit) {
                        bool hopped = OpenSiblingContainer(1, false);
                        if (hopped) {
                            diag.smokeHopCount++;
                            if (doc.pages[currentPage].frame != nullptr) diag.smokeHopInstantHits++;
                            else if (held.valid) diag.smokeHopHeldFrames++;
                            else diag.smokeHopGreyFrames++;
                            diag.smokeHopNextSec = now + 0.08; // ~12.5 Shift+Right taps/sec!
                        } else {
                            diag.smokeHopCount = diag.smokeHopLimit;
                            diag.smokeHopNextSec = now + 0.5;
                        }
                    } else {
                        PROCESS_MEMORY_COUNTERS pmc{};
                        K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
                        auto cs = cachePool.GetStats();
                        mm::LogFmt(mm::LogLevel::Info,
                                   "SMOKE_HOP_DONE hops=%d t1Instant=%d held=%d grey=%d startupFrames=%d frames=%d "
                                   "t1MB=%.1f t2MB=%.1f vramMB=%.1f wsMB=%.1f peakWsMB=%.1f "
                                   "aborted=%llu solidBatches=%llu",
                                   diag.smokeHopCount, diag.smokeHopInstantHits, diag.smokeHopHeldFrames, diag.smokeHopGreyFrames,
                                   diag.smokeHopStartupFrames, diag.smokeFramesPresented,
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
            } else if (diag.smokeThumbsMode) {
                if (diag.smokeThumbsLogged || (now - diag.smokeStartSec) > 8.0 || thumb.items.empty()) {
                    thumbStore.Flush();
                    auto ts = thumbStore.GetStats();
                    mm::LogFmt(mm::LogLevel::Info,
                               "SMOKE_THUMBS_DONE frames=%d items=%zu hits=%d misses=%d commits=%llu elapsed_ms=%.1f",
                               diag.smokeFramesPresented, thumb.items.size(), thumb.hits, thumb.misses,
                               (unsigned long long)ts.commits,
                               (now - thumb.enterTimeSec) * 1000.0);
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
            } else {
                bool hasFrame = (!doc.pages.empty() && doc.pages[currentPage].frame != nullptr);
                if (hasFrame) {
                    uint32_t cRgb = 0, cornerRgb = 0;
                    renderer.GetLastDiagBackBufferRgb(cRgb, cornerRgb);
                    mm::LogFmt(mm::LogLevel::Info,
                               "SMOKE_FRAME frames=%d vramTiles=%zu center=%06X corner=%06X",
                               diag.smokeFramesPresented, renderer.VramCachedTileCount(), cRgb, cornerRgb);
                }
                if (doc.pages.empty() || (hasFrame && diag.smokeFramesPresented >= 3) || (now - diag.smokeStartSec) > 3.0) {
                    auto abi = renderer.GetD2DAbiStatus();
                    mm::LogFmt(mm::LogLevel::Info,
                               "SMOKE_DONE frames=%d hasFrame=%d pages=%zu vramTiles=%zu d2dOk=%d (%.1fx%.1f) warp=%d",
                               diag.smokeFramesPresented, hasFrame ? 1 : 0, doc.pages.size(),
                               renderer.VramCachedTileCount(), abi.getSizeOk ? 1 : 0,
                               abi.reportedW, abi.reportedH, renderer.IsUsingWarp() ? 1 : 0);
                    PostMessageW(hwnd, WM_CLOSE, 0, 0);
                }
            }
        }
    }
}
