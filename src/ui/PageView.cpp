#include "PageView.h"

#include "pdf/PdfiumDocument.h"
#include "util/DocumentSurroundColor.h"

#include <QCoreApplication>
#include <QKeyEvent>
#include <QPainter>
#include <QPaintEvent>
#include <QPointer>
#include <QScrollBar>
#include <QStyle>
#include <QStyleOption>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace trailer {

namespace {

// A page bigger than this many device pixels is rendered only where it is
// visible (a letter page at 1600 % and dpr 2 would otherwise be ~3.5 GB).
constexpr qint64 kMaxFullPagePixels = 4096LL * 4096LL;
// Rows rendered beyond the visible ones, each side.
constexpr int kPrefetchRows = 1;
// Content this much larger than the viewport is rounding, not overflow.
constexpr double kFitSlackPx = 0.5;
// Images kept for pages that are no longer visible.
constexpr int kKeepOffscreen = 8;
// Where the current-page probe sits, as a fraction of the viewport height.
constexpr double kCurrentPageProbe = 0.4;

std::atomic<qint64> s_rowVisits{0};

void countRows(qint64 n) { s_rowVisits.fetch_add(n, std::memory_order_relaxed); }

// One worker for every view: PDFium is serialised anyway, and one thread
// keeps idle at zero threads busy. Jobs carry their own cancel flag and the
// document they need, so a closed tab's jobs finish harmlessly or not at all.
class PageRenderQueue {
  public:
    struct Job {
        std::shared_ptr<PdfiumDocument> doc;
        int page = -1;
        QSize fullSize;
        QRect clip;
        int priority = 0; // lower first
        std::shared_ptr<std::atomic<bool>> cancel;
        std::function<void(QImage)> done; // called on the worker
    };

    static PageRenderQueue &instance() {
        std::lock_guard<std::mutex> g(s_instanceMutex);
        if (!s_instance) {
            s_instance = new PageRenderQueue();
            qAddPostRoutine(&PageRenderQueue::shutdown);
        }
        return *s_instance;
    }

    void submit(Job job) {
        {
            std::lock_guard<std::mutex> g(m_mutex);
            auto pos = std::find_if(m_jobs.begin(), m_jobs.end(),
                                    [&](const Job &j) { return j.priority > job.priority; });
            m_jobs.insert(pos, std::move(job));
        }
        m_cv.notify_one();
    }

    bool idle() {
        std::lock_guard<std::mutex> g(m_mutex);
        return m_jobs.empty() && !m_busy;
    }

  private:
    PageRenderQueue() : m_thread([this] { run(); }) {}
    ~PageRenderQueue() {
        {
            std::lock_guard<std::mutex> g(m_mutex);
            m_stop = true;
            for (Job &j : m_jobs)
                if (j.cancel)
                    j.cancel->store(true);
        }
        m_cv.notify_one();
        m_thread.join();
    }

    static void shutdown() {
        std::lock_guard<std::mutex> g(s_instanceMutex);
        delete s_instance;
        s_instance = nullptr;
    }

    void run() {
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lk(m_mutex);
                m_busy = false;
                m_cv.wait(lk, [this] { return m_stop || !m_jobs.empty(); });
                if (m_stop)
                    return;
                job = std::move(m_jobs.front());
                m_jobs.pop_front();
                m_busy = true;
            }
            if (job.cancel && job.cancel->load())
                continue;
            bool interrupted = false;
            QImage img = job.doc->render(job.page, job.fullSize, job.clip,
                                         PdfiumDocument::NoFlags, true, job.cancel.get(),
                                         &interrupted);
            if (interrupted) {
                if (job.cancel && job.cancel->load())
                    continue;
                // Someone else needed the engine: let them have it, then retry.
                std::this_thread::yield();
                std::lock_guard<std::mutex> g(m_mutex);
                m_jobs.push_front(std::move(job));
                continue;
            }
            if (job.done)
                job.done(std::move(img));
        }
    }

    static std::mutex s_instanceMutex;
    static PageRenderQueue *s_instance;

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Job> m_jobs;
    bool m_stop = false;
    bool m_busy = false;
    std::thread m_thread;
};

std::mutex PageRenderQueue::s_instanceMutex;
PageRenderQueue *PageRenderQueue::s_instance = nullptr;

qreal effectiveDpr(qreal dpr) { return dpr > 0.0 ? dpr : 1.0; }

} // namespace

qint64 PageView::rowVisits() { return s_rowVisits.load(std::memory_order_relaxed); }
void PageView::resetRowVisits() { s_rowVisits.store(0, std::memory_order_relaxed); }

PageView::PageView(QWidget *parent) : QAbstractScrollArea(parent) {
    setFrameShape(QFrame::NoFrame);
    setFocusPolicy(Qt::StrongFocus);
    viewport()->setAttribute(Qt::WA_OpaquePaintEvent);
    verticalScrollBar()->setSingleStep(20);
    horizontalScrollBar()->setSingleStep(20);
}

PageView::~PageView() { dropRenders(); }

int PageView::pageCount() const { return m_doc ? m_doc->pageCount() : 0; }

void PageView::setDocument(std::shared_ptr<PdfiumDocument> doc) {
    const Anchor anchor = anchorNow();
    dropRenders();
    m_cache.clear();
    ++m_generation;
    m_doc = std::move(doc);
    rebuildRows();
    const int n = pageCount();
    if (m_currentPage >= n)
        m_currentPage = std::max(0, n - 1);
    Anchor a = anchor;
    if (a.page >= n)
        a = {std::max(0, n - 1), 0.0};
    relayout(a);
}

void PageView::rebuildRows() {
    m_rows.clear();
    m_pageRow.clear();
    m_rowTopPts.assign(1, 0.0);
    m_spreads.clear();
    m_maxSinglePts = m_maxDoublePts = m_maxRowHeightPts = 0.0;
    const int n = pageCount();
    if (n <= 0)
        return;
    const std::vector<QSizeF> &sizes = m_doc->pageSizes();
    m_pageRow.resize(static_cast<size_t>(n), 0);
    if (m_pageMode == PageMode::TwoPages) {
        m_spreads = spreadsFor(n, m_coverAlone);
        m_rows.reserve(m_spreads.size());
        for (const Spread &s : m_spreads)
            m_rows.push_back({s.left - 1, s.right > 0 ? s.right - 1 : -1});
    } else {
        m_rows.reserve(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i)
            m_rows.push_back({i, -1});
    }
    m_rowTopPts.reserve(m_rows.size() + 1);
    for (int r = 0; r < rowCount(); ++r) {
        const Row &row = m_rows[static_cast<size_t>(r)];
        const QSizeF a = sizes[static_cast<size_t>(row.first)];
        m_pageRow[static_cast<size_t>(row.first)] = r;
        double h = a.height();
        if (row.second >= 0) {
            const QSizeF b = sizes[static_cast<size_t>(row.second)];
            m_pageRow[static_cast<size_t>(row.second)] = r;
            h = std::max(h, b.height());
            m_maxDoublePts = std::max(m_maxDoublePts, a.width() + b.width());
        } else {
            m_maxSinglePts = std::max(m_maxSinglePts, a.width());
        }
        m_maxRowHeightPts = std::max(m_maxRowHeightPts, h);
        m_rowTopPts.push_back(m_rowTopPts.back() + h);
    }
}

double PageView::pixelsPerPoint() const {
    const int dpi = logicalDpiY();
    return m_zoom * (dpi > 0 ? dpi : 72) / 72.0;
}

int PageView::rowOfPage(int page) const {
    if (page < 0 || static_cast<size_t>(page) >= m_pageRow.size())
        return -1;
    return m_pageRow[static_cast<size_t>(page)];
}

double PageView::rowHeightPts(int row) const {
    return m_rowTopPts[static_cast<size_t>(row) + 1] - m_rowTopPts[static_cast<size_t>(row)];
}

double PageView::rowWidthPx(int row, double ppp) const {
    const Row &r = m_rows[static_cast<size_t>(row)];
    double w = m_doc->pageSize(r.first).width() * ppp;
    if (r.second >= 0)
        w += m_gutter + m_doc->pageSize(r.second).width() * ppp;
    return w;
}

double PageView::rowTopPx(int row, double ppp) const {
    if (m_pageMode == PageMode::SinglePage)
        return m_margins.top();
    return m_margins.top() + m_rowTopPts[static_cast<size_t>(row)] * ppp +
           static_cast<double>(m_spacing) * row;
}

double PageView::contentWidthPx(double ppp) const {
    double w = 0.0;
    if (m_pageMode == PageMode::SinglePage) {
        const int row = rowOfPage(m_currentPage);
        if (row >= 0)
            w = rowWidthPx(row, ppp);
    } else {
        w = std::max(m_maxSinglePts * ppp, m_maxDoublePts > 0 ? m_maxDoublePts * ppp + m_gutter : 0);
    }
    return w + m_margins.left() + m_margins.right();
}

double PageView::contentHeightPx(double ppp) const {
    const int rows = rowCount();
    if (rows == 0)
        return 0.0;
    if (m_pageMode == PageMode::SinglePage) {
        const int row = std::max(0, rowOfPage(m_currentPage));
        return m_margins.top() + m_margins.bottom() + rowHeightPts(row) * ppp;
    }
    return m_margins.top() + m_margins.bottom() + m_rowTopPts.back() * ppp +
           static_cast<double>(m_spacing) * (rows - 1);
}

QPointF PageView::contentOffset() const {
    const double ppp = pixelsPerPoint();
    const QSize vp = viewport()->size();
    const double extraX = std::max(0.0, (vp.width() - contentWidthPx(ppp)) / 2.0);
    const double extraY = std::max(0.0, (vp.height() - contentHeightPx(ppp)) / 2.0);
    return {extraX - horizontalScrollBar()->value(), extraY - verticalScrollBar()->value()};
}

int PageView::rowAtContentY(double y) const {
    // Last row whose top is at or above y: the gap below a row belongs to it.
    const int rows = rowCount();
    if (rows == 0)
        return -1;
    if (m_pageMode == PageMode::SinglePage)
        return rowOfPage(m_currentPage);
    const double ppp = pixelsPerPoint();
    int lo = 0, hi = rows - 1, steps = 0;
    while (lo < hi) {
        const int mid = lo + (hi - lo + 1) / 2;
        ++steps;
        if (rowTopPx(mid, ppp) <= y)
            lo = mid;
        else
            hi = mid - 1;
    }
    countRows(steps + 1);
    return lo;
}

std::pair<int, int> PageView::visibleRows() const {
    if (rowCount() == 0)
        return {0, -1};
    if (m_pageMode == PageMode::SinglePage) {
        const int r = rowOfPage(m_currentPage);
        return {r, r};
    }
    const QPointF off = contentOffset();
    const double top = -off.y();
    const double bottom = top + viewport()->height();
    const int first = rowAtContentY(top);
    const double ppp = pixelsPerPoint();
    int last = first;
    while (last + 1 < rowCount() && rowTopPx(last + 1, ppp) < bottom)
        ++last;
    countRows(last - first + 1);
    return {first, last};
}

QRectF PageView::pageRect(int page) const {
    const int row = rowOfPage(page);
    if (row < 0)
        return {};
    if (m_pageMode == PageMode::SinglePage && page != m_currentPage)
        return {};
    const double ppp = pixelsPerPoint();
    const QPointF off = contentOffset();
    const double cw = contentWidthPx(ppp) - m_margins.left() - m_margins.right();
    double x = off.x() + m_margins.left() + (cw - rowWidthPx(row, ppp)) / 2.0;
    const double y = off.y() + rowTopPx(row, ppp);
    const Row &r = m_rows[static_cast<size_t>(row)];
    if (r.second == page)
        x += m_doc->pageSize(r.first).width() * ppp + m_gutter;
    const QSizeF pts = m_doc->pageSize(page);
    return {x, y, pts.width() * ppp, pts.height() * ppp};
}

QPointF PageView::mapFromPage(int page, QPointF pts) const {
    const QRectF r = pageRect(page);
    if (r.isNull())
        return {-1e9, -1e9};
    const double ppp = pixelsPerPoint();
    return {r.x() + pts.x() * ppp, r.y() + pts.y() * ppp};
}

QPointF PageView::mapToPage(int page, QPointF viewportPt) const {
    const QRectF r = pageRect(page);
    const double ppp = pixelsPerPoint();
    if (r.isNull() || ppp <= 0.0)
        return viewportPt;
    return {(viewportPt.x() - r.x()) / ppp, (viewportPt.y() - r.y()) / ppp};
}

int PageView::pageAt(QPointF viewportPt) const {
    if (rowCount() == 0)
        return -1;
    const QPointF off = contentOffset();
    const int row = rowAtContentY(viewportPt.y() - off.y());
    if (row < 0)
        return -1;
    const Row &r = m_rows[static_cast<size_t>(row)];
    for (int p : {r.first, r.second}) {
        if (p >= 0 && pageRect(p).contains(viewportPt))
            return p;
    }
    return -1;
}

std::vector<int> PageView::visiblePages() const {
    std::vector<int> out;
    const auto [first, last] = visibleRows();
    const QRectF vp(viewport()->rect());
    for (int row = first; row >= 0 && row <= last; ++row) {
        const Row &r = m_rows[static_cast<size_t>(row)];
        for (int p : {r.first, r.second})
            if (p >= 0 && pageRect(p).intersects(vp))
                out.push_back(p);
    }
    return out;
}

// The fit zooms are computed from the viewport as it would be without
// scroll bars, less the vertical bar only when the content still overflows
// vertically at the zoom that fills that area. They never read the current
// viewport size, so a scroll bar appearing or disappearing can't change them,
// and fitting can't oscillate between a narrower and a wider zoom.
double PageView::fitZoomForArea(const QSizeF &area, bool page) const {
    const int dpi = logicalDpiY() > 0 ? logicalDpiY() : 72;
    const double dpiScale = dpi / 72.0;
    const double availW = area.width() - m_margins.left() - m_margins.right();
    if (rowCount() == 0 || availW <= 0)
        return m_zoom;
    double z = std::numeric_limits<double>::max();
    if (m_pageMode == PageMode::SinglePage) {
        const int row = rowOfPage(m_currentPage);
        const double w = row >= 0 ? rowWidthPx(row, 1.0) : 0.0;
        if (w > 0)
            z = availW / (w * dpiScale);
    } else {
        if (m_maxSinglePts > 0)
            z = std::min(z, availW / (m_maxSinglePts * dpiScale));
        if (m_maxDoublePts > 0)
            z = std::min(z, (availW - m_gutter) / (m_maxDoublePts * dpiScale));
    }
    if (z == std::numeric_limits<double>::max() || z <= 0.0)
        return m_zoom;
    if (page) {
        const double availH = area.height() - m_margins.top() - m_margins.bottom();
        double h = m_maxRowHeightPts;
        if (m_pageMode == PageMode::SinglePage) {
            const int row = rowOfPage(m_currentPage);
            h = row >= 0 ? rowHeightPts(row) : 0.0;
        }
        if (h > 0 && availH > 0)
            z = std::min(z, availH / (h * dpiScale));
    }
    return z > 0.0 ? z : m_zoom;
}

double PageView::fitZoom(bool page) const {
    const QSizeF full = maximumViewportSize();
    const double z = fitZoomForArea(full, page);
    const double dpiScale = (logicalDpiY() > 0 ? logicalDpiY() : 72) / 72.0;
    if (contentHeightPx(z * dpiScale) <= full.height() + kFitSlackPx)
        return z;
    return fitZoomForArea(QSizeF(full.width() - verticalBarCost(), full.height()), page);
}

// The width a shown vertical scroll bar takes from the viewport, the way
// QAbstractScrollArea lays it out: the bar's size hint, less what it overlaps
// the viewport (all of it for macOS's transient bars), plus the spacing styles
// that frame only the contents put between bar and viewport (macOS: 4 px).
int PageView::verticalBarCost() const {
    QScrollBar *bar = verticalScrollBar();
    QStyleOption opt;
    opt.initFrom(bar);
    const int overlap = style()->pixelMetric(QStyle::PM_ScrollView_ScrollBarOverlap, &opt, bar);
    int cost = bar->sizeHint().width() - overlap;
    if (style()->styleHint(QStyle::SH_ScrollView_FrameOnlyAroundContents, nullptr, this))
        cost += style()->pixelMetric(QStyle::PM_ScrollView_ScrollBarSpacing, nullptr, this);
    return std::max(0, cost);
}

double PageView::fitWidthZoom() const {
    return fitZoom(false);
}

double PageView::fitPageZoom() const {
    return fitZoom(true);
}

PageView::Anchor PageView::anchorNow() const {
    if (rowCount() == 0)
        return {};
    if (m_pageMode == PageMode::SinglePage)
        return {m_currentPage, 0.0};
    const QPointF off = contentOffset();
    const double ppp = pixelsPerPoint();
    const int row = rowAtContentY(-off.y() + m_margins.top());
    if (row < 0)
        return {};
    const int page = m_rows[static_cast<size_t>(row)].first;
    const double yPts = ppp > 0 ? (-off.y() + m_margins.top() - rowTopPx(row, ppp)) / ppp : 0.0;
    // When pinned by goToPage, the pinned page is the anchor.
    if (m_pinnedScroll >= 0 && m_pinnedScroll == verticalScrollBar()->value())
        return {m_currentPage, 0.0};
    return {page, std::max(0.0, yPts)};
}

void PageView::relayout(const Anchor &anchor) {
    if (m_relayingOut)
        return;
    m_relayingOut = true;
    if (m_zoomMode != ZoomMode::Custom)
        setZoomInternal(m_zoomMode == ZoomMode::FitToWidth ? fitWidthZoom() : fitPageZoom());
    const double ppp = pixelsPerPoint();
    const QSize vp = viewport()->size();
    // Less than kFitSlackPx over is rounding, not overflow: a page fitted to
    // the viewport must not get a scroll bar for a fraction of a pixel.
    const int cw = static_cast<int>(std::ceil(contentWidthPx(ppp) - kFitSlackPx));
    const int ch = static_cast<int>(std::ceil(contentHeightPx(ppp) - kFitSlackPx));
    QScrollBar *v = verticalScrollBar();
    QScrollBar *h = horizontalScrollBar();
    // Keep what was at the viewport's horizontal centre there (zoom about the
    // centre, as Preview does); content seen for the first time starts centred.
    const double centreFrac =
        m_lastContentWidth > 0
            ? (h->value() + std::min(vp.width(), m_lastContentWidth) / 2.0) / m_lastContentWidth
            : 0.5;
    m_lastContentWidth = cw;
    h->setRange(0, std::max(0, cw - vp.width()));
    h->setPageStep(vp.width());
    h->setValue(static_cast<int>(std::lround(centreFrac * cw - vp.width() / 2.0)));
    v->setRange(0, std::max(0, ch - vp.height()));
    v->setPageStep(vp.height());
    if (anchor.page >= 0 && rowCount() > 0) {
        if (m_pageMode == PageMode::SinglePage) {
            v->setValue(0);
        } else {
            const int row = rowOfPage(anchor.page);
            const double y = rowTopPx(row, ppp) - m_margins.top() + anchor.yPts * ppp;
            v->setValue(static_cast<int>(std::lround(y)));
        }
    }
    if (m_pinnedScroll >= 0)
        m_pinnedScroll = v->value();
    m_relayingOut = false;
    updateCurrentPageFromScroll();
    viewport()->update();
    emit geometryChanged();
    requestRenders();
}

void PageView::setZoomInternal(double factor) {
    if (!(factor > 0.0) || qFuzzyCompare(factor, m_zoom))
        return;
    m_zoom = factor;
    ++m_generation; // cached images are kept and scaled until fresh ones arrive
    emit zoomFactorChanged(m_zoom);
}

void PageView::setZoomFactor(double factor) {
    if (!(factor > 0.0))
        return;
    const Anchor a = anchorNow();
    setZoomInternal(factor);
    relayout(a);
}

void PageView::setZoomMode(ZoomMode mode) {
    const Anchor a = anchorNow();
    const bool changed = mode != m_zoomMode;
    m_zoomMode = mode;
    relayout(a);
    if (changed)
        emit zoomModeChanged(mode);
}

void PageView::setPageMode(PageMode mode) {
    if (mode == m_pageMode)
        return;
    const int page = m_currentPage;
    m_pageMode = mode;
    rebuildRows();
    m_cache.clear();
    dropRenders();
    m_currentPage = std::clamp(page, 0, std::max(0, pageCount() - 1));
    relayout({m_currentPage, 0.0});
    goToPage(m_currentPage);
    emit pageModeChanged(mode);
}

void PageView::setCoverAlone(bool coverAlone) {
    if (coverAlone == m_coverAlone)
        return;
    m_coverAlone = coverAlone;
    if (m_pageMode == PageMode::TwoPages) {
        const int page = m_currentPage;
        rebuildRows();
        relayout({page, 0.0});
    }
}

void PageView::goToPage(int page) {
    if (page < 0 || page >= pageCount())
        return;
    if (m_pageMode == PageMode::SinglePage) {
        const bool changed = page != m_currentPage;
        m_currentPage = page;
        relayout({page, 0.0});
        m_pinnedScroll = verticalScrollBar()->value();
        if (changed)
            emit currentPageChanged(page);
        return;
    }
    const double ppp = pixelsPerPoint();
    const int row = rowOfPage(page);
    const int y = static_cast<int>(std::lround(rowTopPx(row, ppp) - m_margins.top()));
    // The pin must be in place before the scroll fires, so the scroll's
    // current-page update keeps this page.
    m_pinnedScroll = std::clamp(y, 0, verticalScrollBar()->maximum());
    setCurrentPage(page);
    verticalScrollBar()->setValue(m_pinnedScroll);
    m_pinnedScroll = verticalScrollBar()->value();
}

void PageView::ensureVisible(int page, QRectF rectPts) {
    if (page < 0 || page >= pageCount())
        return;
    if (m_pageMode == PageMode::SinglePage && page != m_currentPage)
        goToPage(page);
    QRectF r = pageRect(page);
    if (r.isNull()) {
        goToPage(page);
        r = pageRect(page);
    }
    const double ppp = pixelsPerPoint();
    const QRectF target(r.x() + rectPts.x() * ppp, r.y() + rectPts.y() * ppp,
                        rectPts.width() * ppp, rectPts.height() * ppp);
    const QRectF vp(viewport()->rect().adjusted(16, 16, -16, -16));
    QScrollBar *v = verticalScrollBar();
    QScrollBar *h = horizontalScrollBar();
    if (target.top() < vp.top() || target.bottom() > vp.bottom())
        v->setValue(v->value() + static_cast<int>(std::lround(target.center().y() -
                                                              viewport()->height() / 2.0)));
    if (target.left() < vp.left() || target.right() > vp.right())
        h->setValue(h->value() + static_cast<int>(std::lround(target.center().x() -
                                                              viewport()->width() / 2.0)));
    // The match's page is the one the user is looking at now.
    m_pinnedScroll = v->value();
    setCurrentPage(page);
}

int PageView::nextPageIndex() const {
    if (m_pageMode != PageMode::TwoPages)
        return m_currentPage + 1;
    const int row = rowOfPage(m_currentPage);
    if (row < 0)
        return m_currentPage;
    return m_rows[static_cast<size_t>(std::min(row + 1, rowCount() - 1))].first;
}

int PageView::previousPageIndex() const {
    if (m_pageMode != PageMode::TwoPages)
        return m_currentPage - 1;
    const int row = rowOfPage(m_currentPage);
    if (row < 0)
        return m_currentPage;
    return m_rows[static_cast<size_t>(std::max(row - 1, 0))].first;
}

void PageView::setCurrentPage(int page) {
    if (page == m_currentPage)
        return;
    m_currentPage = page;
    emit currentPageChanged(page);
}

void PageView::updateCurrentPageFromScroll() {
    if (m_pageMode == PageMode::SinglePage || rowCount() == 0)
        return;
    if (m_pinnedScroll >= 0 && m_pinnedScroll == verticalScrollBar()->value())
        return;
    m_pinnedScroll = -1;
    const QPointF off = contentOffset();
    const double probe = -off.y() + viewport()->height() * kCurrentPageProbe;
    const int row = rowAtContentY(probe);
    if (row >= 0)
        setCurrentPage(m_rows[static_cast<size_t>(row)].first);
}

void PageView::scrollContentsBy(int, int) {
    if (m_relayingOut)
        return;
    updateCurrentPageFromScroll();
    viewport()->update();
    emit geometryChanged();
    requestRenders();
}

void PageView::resizeEvent(QResizeEvent *event) {
    const Anchor a = anchorNow();
    QAbstractScrollArea::resizeEvent(event);
    relayout(a);
}

void PageView::changeEvent(QEvent *event) {
    QAbstractScrollArea::changeEvent(event);
    if (event->type() == QEvent::PaletteChange)
        viewport()->update();
}

void PageView::showEvent(QShowEvent *event) {
    QAbstractScrollArea::showEvent(event);
    requestRenders();
}

bool PageView::viewportEvent(QEvent *event) {
    // A screen change (dpr) needs sharper or smaller images.
    if (event->type() == QEvent::DevicePixelRatioChange) {
        ++m_generation;
        requestRenders();
    }
    return QAbstractScrollArea::viewportEvent(event);
}

void PageView::keyPressEvent(QKeyEvent *e) {
    const int key = e->key();
    QScrollBar *v = verticalScrollBar();
    if (m_pageMode == PageMode::SinglePage) {
        // In a fit mode the whole page is on screen, so Down steps to the next
        // page outright; at a custom zoom it scrolls first, then steps.
        const bool fit = m_zoomMode != ZoomMode::Custom;
        const bool downReady = fit || v->value() >= v->maximum();
        const bool upReady = fit || v->value() <= v->minimum();
        if ((key == Qt::Key_Down || key == Qt::Key_PageDown || key == Qt::Key_Space) &&
            downReady && m_currentPage + 1 < pageCount()) {
            goToPage(m_currentPage + 1);
            e->accept();
            return;
        }
        if ((key == Qt::Key_Up || key == Qt::Key_PageUp) && upReady && m_currentPage > 0) {
            goToPage(m_currentPage - 1);
            v->setValue(v->maximum());
            m_pinnedScroll = v->value();
            e->accept();
            return;
        }
        if (key == Qt::Key_Down || key == Qt::Key_Space) {
            v->setValue(v->value() + v->pageStep());
            e->accept();
            return;
        }
        if (key == Qt::Key_Up) {
            v->setValue(v->value() - v->pageStep());
            e->accept();
            return;
        }
    } else {
        // Continuous and Two Pages: a screenful per press, as in Preview.
        // PageUp/PageDown stay with MainWindow's Previous/Next Page.
        if (key == Qt::Key_Down || key == Qt::Key_Space) {
            v->setValue(v->value() + v->pageStep());
            e->accept();
            return;
        }
        if (key == Qt::Key_Up) {
            v->setValue(v->value() - v->pageStep());
            e->accept();
            return;
        }
    }
    QAbstractScrollArea::keyPressEvent(e);
}

void PageView::paintEvent(QPaintEvent *event) {
    QPainter painter(viewport());
    painter.fillRect(event->rect(), documentSurroundColor(viewport()->palette()));
    if (!m_doc || rowCount() == 0)
        return;
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    const auto [first, last] = visibleRows();
    const double ppp = pixelsPerPoint();
    const qreal dpr = effectiveDpr(viewport()->devicePixelRatioF());
    for (int row = first; row >= 0 && row <= last; ++row) {
        const Row &r = m_rows[static_cast<size_t>(row)];
        for (int p : {r.first, r.second}) {
            if (p < 0)
                continue;
            const QRectF pr = pageRect(p);
            if (!pr.intersects(QRectF(event->rect())))
                continue;
            painter.fillRect(pr, Qt::white);
            auto it = m_cache.constFind(p);
            if (it != m_cache.constEnd() && !it->image.isNull() && !it->fullSize.isEmpty()) {
                // Map the cached clip (in its own full-page pixels) onto the
                // page rectangle as laid out now; scaled until a fresh render
                // for this zoom arrives.
                const double sx = pr.width() / it->fullSize.width();
                const double sy = pr.height() / it->fullSize.height();
                const QRectF target(pr.x() + it->clip.x() * sx, pr.y() + it->clip.y() * sy,
                                    it->clip.width() * sx, it->clip.height() * sy);
                painter.drawImage(target, it->image,
                                  QRectF(QPointF(0, 0), QSizeF(it->image.size())));
            }
            painter.setPen(QColor(0, 0, 0, 40));
            painter.drawRect(pr.adjusted(-0.5, -0.5, 0.5, 0.5));
        }
    }
    Q_UNUSED(ppp);
    Q_UNUSED(dpr);
}

QImage PageView::renderedImage(int page) const {
    auto it = m_cache.constFind(page);
    return it == m_cache.constEnd() ? QImage() : it->image;
}

bool PageView::hasPendingRenders() const { return !m_inFlight.isEmpty(); }

void PageView::dropRenders() {
    for (auto it = m_inFlight.begin(); it != m_inFlight.end(); ++it)
        it.value()->store(true);
    m_inFlight.clear();
    m_inFlightSize.clear();
}

void PageView::requestRenders() {
    if (!m_doc || rowCount() == 0 || !isVisible())
        return;
    const auto [first, last] = visibleRows();
    if (first < 0 || last < first)
        return;
    const int from = std::max(0, first - kPrefetchRows);
    const int to = std::min(rowCount() - 1, last + kPrefetchRows);
    const qreal dpr = effectiveDpr(viewport()->devicePixelRatioF());
    const QRectF vp(viewport()->rect());

    QHash<int, std::pair<QSize, QRect>> wanted; // page -> full size, clip
    QList<int> order;
    for (int row = from; row <= to; ++row) {
        const Row &r = m_rows[static_cast<size_t>(row)];
        for (int p : {r.first, r.second}) {
            if (p < 0)
                continue;
            const QRectF pr = pageRect(p);
            if (pr.isNull())
                continue;
            const QSize full(std::max(1, static_cast<int>(std::lround(pr.width() * dpr))),
                             std::max(1, static_cast<int>(std::lround(pr.height() * dpr))));
            QRect clip(QPoint(0, 0), full);
            if (static_cast<qint64>(full.width()) * full.height() > kMaxFullPagePixels) {
                // Only the visible part, with a quarter-viewport margin.
                const QRectF vis = pr.intersected(vp.adjusted(-vp.width() / 4, -vp.height() / 4,
                                                              vp.width() / 4, vp.height() / 4));
                if (vis.isEmpty())
                    continue;
                clip = QRectF((vis.x() - pr.x()) * dpr, (vis.y() - pr.y()) * dpr,
                              vis.width() * dpr, vis.height() * dpr)
                           .toAlignedRect()
                           .intersected(QRect(QPoint(0, 0), full));
            }
            wanted.insert(p, {full, clip});
            order.push_back(p);
        }
    }

    // Cancel what is no longer wanted, or wanted at another size.
    for (auto it = m_inFlight.begin(); it != m_inFlight.end();) {
        auto w = wanted.constFind(it.key());
        if (w == wanted.constEnd() || m_inFlightSize.value(it.key()) != w->first) {
            it.value()->store(true);
            m_inFlightSize.remove(it.key());
            it = m_inFlight.erase(it);
        } else {
            ++it;
        }
    }
    // Forget images far from view.
    if (m_cache.size() > wanted.size() + kKeepOffscreen) {
        for (auto it = m_cache.begin(); it != m_cache.end();) {
            if (!wanted.contains(it.key()))
                it = m_cache.erase(it);
            else
                ++it;
        }
    }

    const QPointer<PageView> guard(this);
    const quint64 gen = m_generation;
    int priority = 0;
    for (int p : order) {
        const auto [full, clip] = wanted.value(p);
        auto c = m_cache.constFind(p);
        const bool fresh = c != m_cache.constEnd() && c->fullSize == full && c->clip.contains(clip);
        const bool visible = pageRect(p).intersects(vp);
        ++priority;
        if (fresh || m_inFlight.contains(p))
            continue;
        auto cancel = std::make_shared<std::atomic<bool>>(false);
        m_inFlight.insert(p, cancel);
        m_inFlightSize.insert(p, full);
        PageRenderQueue::Job job;
        job.doc = m_doc;
        job.page = p;
        job.fullSize = full;
        job.clip = clip;
        job.priority = visible ? priority : 1000 + priority;
        job.cancel = cancel;
        job.done = [guard, gen, p, full, clip, dpr](QImage img) {
            QCoreApplication *app = QCoreApplication::instance();
            if (!app)
                return;
            img.setDevicePixelRatio(dpr);
            QMetaObject::invokeMethod(
                app,
                [guard, gen, p, full, clip, img]() {
                    if (guard)
                        guard->onRendered(gen, p, full, clip, img);
                },
                Qt::QueuedConnection);
        };
        PageRenderQueue::instance().submit(std::move(job));
    }
}

void PageView::onRendered(quint64 generation, int page, QSize fullSize, QRect clip, QImage image) {
    if (m_inFlightSize.value(page) == fullSize) {
        m_inFlight.remove(page);
        m_inFlightSize.remove(page);
    }
    Q_UNUSED(generation);
    if (image.isNull())
        return;
    // A result for a size the layout no longer uses is still better than
    // nothing until the right one lands; keep it only if nothing fresher is
    // cached.
    const QRectF pr = pageRect(page);
    const qreal dpr = effectiveDpr(viewport()->devicePixelRatioF());
    const QSize want(std::max(1, static_cast<int>(std::lround(pr.width() * dpr))),
                     std::max(1, static_cast<int>(std::lround(pr.height() * dpr))));
    auto it = m_cache.constFind(page);
    if (fullSize != want && it != m_cache.constEnd() && it->fullSize == want)
        return;
    m_cache.insert(page, {std::move(image), fullSize, clip});
    if (!pr.isNull())
        viewport()->update(pr.toAlignedRect().adjusted(-1, -1, 1, 1));
    // A scroll while this was rendering found it in flight and asked for
    // nothing, so look again whenever the result is for another size or is
    // only a clip, which the view may have moved past meanwhile.
    // requestRenders() asks only for what the cache doesn't already cover.
    if (fullSize != want || clip != QRect(QPoint(0, 0), fullSize))
        requestRenders();
}

} // namespace trailer
