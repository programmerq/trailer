#pragma once

// The PDF page view: Single Page, Continuous and Two Pages in one widget, and
// the one owner of page geometry. Everything that maps between a page point
// and a viewport pixel (annotation overlay, text layer, form overlay, tests)
// asks this class, so marks land where the page is painted in every mode.
//
// Geometry. A page is (points x pixelsPerPoint()) logical pixels, where
// pixelsPerPoint() = zoomFactor() x logicalDpiY / 72: "100 %" is the page's
// physical size, the same scale QPdfView used. Pages stack in rows (one page per
// row, or a facing spread in Two Pages) separated by pageSpacing(), inside
// documentMargins(), centred in the viewport when smaller than it. Row tops
// are prefix sums built once per document, so every scroll, zoom or resize
// finds the visible rows by binary search: O(visible pages + log N).
//
// Rendering. The GUI thread never calls the PDF engine: visible pages and
// one row either side are rendered on a single worker (PageRenderQueue in
// the .cpp), and a page paints as white paper until its image arrives. A
// render that is no longer wanted (scrolled away, zoom changed) is cancelled
// inside PDFium. Above kMaxFullPagePixels the view renders only the visible
// part of a page.
//
// The current page is the one under a line 40 % down the viewport (as in
// QPdfView), except right after goToPage(), which pins the page it was asked
// for until the user scrolls.

#include "document/SpreadLayout.h"

#include <QAbstractScrollArea>
#include <QHash>
#include <QImage>
#include <QMargins>

#include <atomic>
#include <memory>
#include <vector>

namespace trailer {

class PdfiumDocument;

class PageView : public QAbstractScrollArea {
    Q_OBJECT

  public:
    enum class PageMode { SinglePage, Continuous, TwoPages };
    enum class ZoomMode { Custom, FitToWidth, FitInView };

    explicit PageView(QWidget *parent = nullptr);
    ~PageView() override;

    // Lays the document out (O(pages) once) and keeps the current page when
    // it still exists. Null clears the view.
    void setDocument(std::shared_ptr<PdfiumDocument> doc);
    const std::shared_ptr<PdfiumDocument> &document() const { return m_doc; }
    int pageCount() const;

    PageMode pageMode() const { return m_pageMode; }
    void setPageMode(PageMode mode);
    // Two Pages: page 1 alone on the right, as a book's cover (default), or
    // paired from page 1.
    void setCoverAlone(bool coverAlone);
    bool coverAlone() const { return m_coverAlone; }

    ZoomMode zoomMode() const { return m_zoomMode; }
    void setZoomMode(ZoomMode mode);
    // In a fit mode this is the factor the fit produced; setting it does not
    // leave the fit mode (call setZoomMode(Custom) first).
    double zoomFactor() const { return m_zoom; }
    void setZoomFactor(double factor);
    // The factor each fit mode would produce for the current mode and viewport.
    double fitWidthZoom() const;
    double fitPageZoom() const;

    QMargins documentMargins() const { return m_margins; }
    int pageSpacing() const { return m_spacing; }
    double pixelsPerPoint() const;

    int currentPage() const { return m_currentPage; }
    // Shows `page`: its row's top at the viewport top (Continuous, Two
    // Pages), or that page alone (Single Page).
    void goToPage(int page);
    // Brings `rectPts` on `page` into view, scrolling as little as possible.
    void ensureVisible(int page, QRectF rectPts);
    int nextPageIndex() const;
    int previousPageIndex() const;
    // Spreads in Two Pages; otherwise one row per page.
    const std::vector<Spread> &spreads() const { return m_spreads; }

    // Viewport coordinates of `page`'s rectangle; empty when the page is not
    // laid out (another page in Single Page).
    QRectF pageRect(int page) const;
    QPointF mapFromPage(int page, QPointF pts) const;
    QPointF mapToPage(int page, QPointF viewportPt) const;
    // The page under a viewport point, or -1.
    int pageAt(QPointF viewportPt) const;
    // Pages whose rectangles intersect the viewport, in order.
    std::vector<int> visiblePages() const;

    // The rendered image the view holds for `page` (device pixels, dpr
    // stamped), or null; for tests.
    QImage renderedImage(int page) const;
    bool hasPendingRenders() const;

    // Counting instrumentation for the perf tests: rows looked at by the
    // layout code (binary-search steps and visible-row walks).
    static qint64 rowVisits();
    static void resetRowVisits();

  signals:
    void currentPageChanged(int page);
    void zoomFactorChanged(double factor);
    void zoomModeChanged(PageView::ZoomMode mode);
    void pageModeChanged(PageView::PageMode mode);
    // Any change that moves a page in the viewport: scroll, zoom, resize,
    // mode switch, relayout. Overlays repaint and re-place on it.
    void geometryChanged();

  protected:
    void paintEvent(QPaintEvent *event) override;
    void resizeEvent(QResizeEvent *event) override;
    void scrollContentsBy(int dx, int dy) override;
    void keyPressEvent(QKeyEvent *event) override;
    void changeEvent(QEvent *event) override;
    void showEvent(QShowEvent *event) override;
    bool viewportEvent(QEvent *event) override;

  private:
    struct Row {
        int first = -1;
        int second = -1; // -1: one page in this row
    };
    struct Cached {
        QImage image;    // device pixels, dpr stamped
        QSize fullSize;  // device size of the whole page it was rendered for
        QRect clip;      // part of the page it holds, in fullSize pixels
    };
    struct Anchor {
        int page = -1;
        double yPts = 0.0; // page point at the viewport's top edge
    };

    void rebuildRows();
    void relayout(const Anchor &anchor);
    Anchor anchorNow() const;
    void applyFitZoom();
    void setZoomInternal(double factor);

    int rowCount() const { return static_cast<int>(m_rows.size()); }
    int rowOfPage(int page) const;
    double rowHeightPts(int row) const;
    double rowWidthPx(int row, double ppp) const;
    double rowTopPx(int row, double ppp) const; // content coordinates
    double contentWidthPx(double ppp) const;
    double contentHeightPx(double ppp) const;
    double fitZoomForArea(const QSizeF &area, bool page) const;
    double fitZoom(bool page) const;
    int verticalBarCost() const;
    QPointF contentOffset() const; // viewport position of content (0,0)
    int rowAtContentY(double y) const;
    std::pair<int, int> visibleRows() const;

    void updateCurrentPageFromScroll();
    void setCurrentPage(int page);
    void requestRenders();
    void onRendered(quint64 generation, int page, QSize fullSize, QRect clip, QImage image);
    void dropRenders();

    std::shared_ptr<PdfiumDocument> m_doc;
    std::vector<Row> m_rows;
    std::vector<int> m_pageRow;
    std::vector<double> m_rowTopPts; // prefix sums, size rows + 1
    std::vector<Spread> m_spreads;
    double m_maxSinglePts = 0.0; // widest one-page row
    double m_maxDoublePts = 0.0; // widest two-page row, points of both pages
    double m_maxRowHeightPts = 0.0;

    PageMode m_pageMode = PageMode::Continuous;
    ZoomMode m_zoomMode = ZoomMode::Custom;
    bool m_coverAlone = true;
    double m_zoom = 1.0;
    QMargins m_margins{8, 8, 8, 8};
    int m_spacing = 8;
    int m_gutter = 8;

    int m_currentPage = 0;
    int m_pinnedScroll = -1; // scroll value goToPage left; -1 = not pinned
    // Content width at the last relayout, so a relayout keeps the same point of
    // the content at the viewport's horizontal centre; 0 = none yet.
    int m_lastContentWidth = 0;
    bool m_relayingOut = false;

    // Render bookkeeping. m_generation changes whenever cached images stop
    // matching the layout (document or zoom), so late results are dropped.
    quint64 m_generation = 1;
    QHash<int, Cached> m_cache;
    QHash<int, std::shared_ptr<std::atomic<bool>>> m_inFlight; // page -> cancel flag
    QHash<int, QSize> m_inFlightSize;
};

} // namespace trailer
