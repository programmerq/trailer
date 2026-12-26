// Structural performance test (f): page geometry costs no engine calls.
//
// THE DEFECT THIS GUARDS (measured, 2026-08-03). PdfDocument's
// document->view coordinate mapping once walked the whole document per
// conversion, asking the PDF engine for every page's size each time; since
// that mapping runs per polygon point of every selectable-text block, per
// annotation and per mouse move, opening one 2603-page PDF made 739,417
// engine calls in the first paint.
//
// THE INVARIANT: page sizes are read once per engine document, on the open
// worker (PdfiumDocument::open), and the PageView owns all page geometry, so
// a coordinate conversion makes no engine call at all. A page-graph edit
// reopens the engine document, which re-reads the sizes.
//
// Counts (PdfiumDocument::engineCalls, every locked entry into PDFium),
// never clocks. Uses the checked-in corpus (text_20page.pdf), whose page 0
// carries native text, so the selectable-text layer has real blocks to convert.

#include "document/DocumentRegistry.h"
#include "document/PdfAdapter.h"
#include "document/SelectableTextStore.h"
#include "pdf/PdfiumDocument.h"
#include "ui/PageView.h"
#include "ui/SelectableTextLayer.h"

#include <QFile>
#include <QPainter>
#include <QPdfWriter>
#include <QScrollBar>
#include <QTemporaryDir>
#include <QThreadPool>
#include <QWidget>
#include <QtTest/QtTest>

#include <cmath>
#include <functional>
#include <memory>

using namespace trailer;

namespace {
QString corpus(const QString &name) {
    return QStringLiteral("%1/%2").arg(QStringLiteral(TRAILER_PERF_CORPUS_DIR), name);
}

bool writeBlankPdf(const QString &path, int pages) {
    QPdfWriter writer(path);
    writer.setPageSize(QPageSize(QPageSize::Letter));
    QPainter painter(&writer);
    for (int i = 1; i < pages; ++i)
        writer.newPage();
    return painter.end();
}

// `pages` pages that all draw one shared, dense content stream: 60 lines of
// text with the word "Needle" on each, so every page has one match.
bool writeDensePdf(const QString &path, int pages) {
    QByteArray content = "BT /F1 9 Tf 36 760 Td 11 TL\n";
    for (int l = 0; l < 60; ++l)
        content += "(" + QByteArray(l == 0 ? "Needle" : "Thread") +
                   " lorem ipsum dolor sit amet consectetur adipiscing elit sed do "
                   "eiusmod tempor incididunt ut labore) '\n";
    content += "ET";
    QByteArray out = "%PDF-1.4\n";
    std::vector<qint64> offsets;
    auto obj = [&](const QByteArray &body) {
        offsets.push_back(out.size());
        out += QByteArray::number(qint64(offsets.size())) + " 0 obj\n" + body + "\nendobj\n";
    };
    obj("<< /Type /Catalog /Pages 2 0 R >>");
    QByteArray kids;
    for (int i = 0; i < pages; ++i)
        kids += QByteArray::number(5 + i) + " 0 R ";
    obj("<< /Type /Pages /Kids [" + kids + "] /Count " + QByteArray::number(pages) + " >>");
    obj("<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>");
    obj("<< /Length " + QByteArray::number(content.size()) + " >>\nstream\n" + content +
        "\nendstream");
    for (int i = 0; i < pages; ++i)
        obj("<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
            "/Resources << /Font << /F1 3 0 R >> >> /Contents 4 0 R >>");
    const qint64 xref = out.size();
    out += "xref\n0 " + QByteArray::number(qint64(offsets.size()) + 1) + "\n0000000000 65535 f \n";
    for (qint64 off : offsets)
        out += QByteArray::number(off).rightJustified(10, '0') + " 00000 n \n";
    out += "trailer\n<< /Size " + QByteArray::number(qint64(offsets.size()) + 1) +
           " /Root 1 0 R >>\nstartxref\n" + QByteArray::number(xref) + "\n%%EOF";
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(out) == out.size();
}

struct ViewCounts {
    qint64 guiEngineCalls = 0;
    qint64 maxRowVisitsPerEvent = 0;
};

// Shows a PageView on `path` in `mode`, then counts, per event, the page rows
// it visits across 3 scroll steps, 1 zoom and 1 resize, and the GUI thread's
// engine calls across those and a switch to the next mode.
ViewCounts countView(const QString &path, PageView::PageMode mode) {
    ViewCounts out;
    PdfiumDocument::OpenError err = PdfiumDocument::OpenError::None;
    auto pdf = PdfiumDocument::open(path, QString(), &err);
    if (!pdf)
        return {-1, -1};
    PageView view;
    view.resize(800, 600);
    view.setPageMode(mode);
    view.setDocument(pdf);
    view.show();
    if (!QTest::qWaitForWindowExposed(&view))
        return {-1, -1};
    if (!QTest::qWaitFor([&] { return !view.hasPendingRenders(); }, 10000))
        return {-1, -1};

    PdfiumDocument::resetEngineCallCounts();
    // Counts what the event's handler does, synchronously; rendering and its
    // results are drained afterwards, outside the count, so the number doesn't
    // depend on how fast the worker is.
    const auto measure = [&](const std::function<void()> &step) {
        PageView::resetRowVisits();
        step();
        out.maxRowVisitsPerEvent = std::max(out.maxRowVisitsPerEvent, PageView::rowVisits());
        QTest::qWaitFor([&] { return !view.hasPendingRenders(); }, 10000);
        QCoreApplication::processEvents();
    };
    QScrollBar *v = view.verticalScrollBar();
    for (int i = 0; i < 3; ++i)
        measure([&] { v->setValue(v->value() + 300); });
    measure([&] { view.setZoomFactor(view.zoomFactor() * 1.25); });
    measure([&] { view.resize(900, 640); });
    view.setPageMode(mode == PageView::PageMode::TwoPages ? PageView::PageMode::Continuous
                                                          : PageView::PageMode::TwoPages);
    QCoreApplication::processEvents();
    out.guiEngineCalls = PdfiumDocument::guiThreadEngineCalls();
    view.setDocument(nullptr);
    return out;
}
} // namespace

class TestPerfPageGeometry : public QObject {
    Q_OBJECT
  private slots:
    void cleanup() { QThreadPool::globalInstance()->waitForDone(); }

    void coordinateConversionsMakeNoEngineCalls();
    void pageGraphMutationRereadsPageSizes();
    void viewWorkDoesNotGrowWithPageCount_data();
    void viewWorkDoesNotGrowWithPageCount();
    void visiblePageRendersDuringLongSearch();
    void clippedRenderCatchesUpWithScrollDuringIt();
};

void TestPerfPageGeometry::coordinateConversionsMakeNoEngineCalls() {
    DocumentRegistry registry;
    registry.registerAdapter(std::make_unique<PdfAdapter>());
    auto doc = registry.open(corpus(QStringLiteral("text_20page.pdf")));
    QVERIFY(doc != nullptr);
    QCOMPARE(doc->pageCount(), 20);

    std::unique_ptr<QWidget> view(doc->createView(nullptr));
    QVERIFY(view != nullptr);
    auto *pageView = qobject_cast<PageView *>(view.get());
    QVERIFY2(pageView != nullptr, "createView must return the PageView");

    auto *layer = view->findChild<SelectableTextLayer *>();
    QVERIFY2(layer != nullptr, "the PDF view must carry a SelectableTextLayer");
    auto *store = doc->selectableText();
    QVERIFY(store != nullptr);
    QVERIFY2(!store->blocks(0).empty(),
             "corpus page 0 must carry native text blocks, or this slot would "
             "assert nothing (the rebuild would have no points to convert)");

    layer->setCurrentPage(0);
    (void)layer->isPointOverText(QPointF(10, 10));
    const qint64 before = PdfiumDocument::engineCalls();

    for (int i = 0; i < 25; ++i) {
        layer->setCurrentPage(0);
        (void)layer->isPointOverText(QPointF(10, 10));
        layer->setCurrentPage(1);
        (void)layer->isPointOverText(QPointF(10, 10));
        (void)pageView->mapFromPage(19, QPointF(100, 100));
        (void)pageView->pageAt(QPointF(50, 50));
        (void)doc->pageSizeHint(i % 20);
    }

    QCOMPARE(PdfiumDocument::engineCalls() - before, qint64(0));
}

void TestPerfPageGeometry::pageGraphMutationRereadsPageSizes() {
    DocumentRegistry registry;
    registry.registerAdapter(std::make_unique<PdfAdapter>());
    auto doc = registry.open(corpus(QStringLiteral("text_20page.pdf")));
    QVERIFY(doc != nullptr);
    QCOMPARE(doc->pageCount(), 20);

    const QSizeF beforeRotate = doc->pageSizeHint(0);
    QVERIFY(!beforeRotate.isEmpty());

    doc->rotatePage(0, 90);

    const QSizeF afterRotate = doc->pageSizeHint(0);
    QCOMPARE(afterRotate.width(), beforeRotate.height());
    QCOMPARE(afterRotate.height(), beforeRotate.width());
}

void TestPerfPageGeometry::viewWorkDoesNotGrowWithPageCount_data() {
    QTest::addColumn<int>("mode");
    QTest::newRow("continuous") << int(PageView::PageMode::Continuous);
    QTest::newRow("single") << int(PageView::PageMode::SinglePage);
    QTest::newRow("twoPages") << int(PageView::PageMode::TwoPages);
}

// Scroll, zoom and resize visit O(visible rows + log N) page rows, and none of
// it (nor a mode switch) calls the engine on the GUI thread: rendering runs on
// the view's worker and page sizes were read at open.
void TestPerfPageGeometry::viewWorkDoesNotGrowWithPageCount() {
    QFETCH(int, mode);
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const int big = 20000;
    const QString one = dir.filePath(QStringLiteral("one.pdf"));
    const QString many = dir.filePath(QStringLiteral("many.pdf"));
    QVERIFY(writeBlankPdf(one, 1));
    QVERIFY(writeBlankPdf(many, big));

    const ViewCounts small = countView(one, PageView::PageMode(mode));
    const ViewCounts large = countView(many, PageView::PageMode(mode));
    qInfo().noquote() << QStringLiteral("rows visited per event: %1 at 1 page, %2 at %3 pages; "
                                        "GUI-thread engine calls: %4 and %5")
                             .arg(small.maxRowVisitsPerEvent)
                             .arg(large.maxRowVisitsPerEvent)
                             .arg(big)
                             .arg(small.guiEngineCalls)
                             .arg(large.guiEngineCalls);
    QVERIFY(small.maxRowVisitsPerEvent >= 0 && large.maxRowVisitsPerEvent >= 0);
    QCOMPARE(small.guiEngineCalls, qint64(0));
    QCOMPARE(large.guiEngineCalls, qint64(0));
    const qint64 bound = small.maxRowVisitsPerEvent + 4 * qint64(std::ceil(std::log2(big)));
    QVERIFY2(large.maxRowVisitsPerEvent <= bound,
             qPrintable(QStringLiteral("%1 row visits per event at %2 pages; the bound is %3")
                            .arg(large.maxRowVisitsPerEvent)
                            .arg(big)
                            .arg(bound)));
}

QTEST_MAIN(TestPerfPageGeometry)
#include "test_perf_page_geometry.moc"

// A search walks every page off the GUI thread; the page the reader scrolls
// to must still render, and its text load, while that search is running,
// not after it. Every page holds one match, so the match count says how far
// the search had got when the page arrived.
void TestPerfPageGeometry::visiblePageRendersDuringLongSearch() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const int pages = 1500;
    const QString path = dir.filePath(QStringLiteral("dense.pdf"));
    QVERIFY(writeDensePdf(path, pages));
    DocumentRegistry registry;
    registry.registerAdapter(std::make_unique<PdfAdapter>());
    auto doc = registry.open(path);
    QVERIFY(doc != nullptr);
    QTRY_COMPARE(doc->pageCount(), pages);
    std::unique_ptr<QWidget> view(doc->createView(nullptr));
    auto *pageView = qobject_cast<PageView *>(view.get());
    QVERIFY(pageView != nullptr);
    view->resize(800, 600);
    view->show();
    QVERIFY(QTest::qWaitForWindowExposed(view.get()));
    QTRY_VERIFY(!pageView->hasPendingRenders());

    doc->setSearchQuery(QStringLiteral("needle"));
    QTRY_VERIFY(doc->searchMatchCount() > 0); // the search is under way
    const int target = pages / 2;
    pageView->goToPage(target);
    QTRY_VERIFY_WITH_TIMEOUT(!pageView->renderedImage(target).isNull(), 60000);
    const int matchesWhenRendered = doc->searchMatchCount();
    qInfo().noquote() << QStringLiteral("page %1 rendered with %2 of %3 pages searched")
                             .arg(target)
                             .arg(matchesWhenRendered)
                             .arg(pages);
    QVERIFY2(matchesWhenRendered < pages / 2,
             qPrintable(QStringLiteral("the visible page waited for the search: it arrived "
                                       "after %1 of %2 pages were searched")
                            .arg(matchesWhenRendered)
                            .arg(pages)));
    doc->clearSearch();
}

// Above kMaxFullPagePixels a page renders only around the viewport. Two
// scrolls before that render lands (the second finds it in flight) must
// still end with the viewport filled, with no further input: the same
// pixels as a view that went straight to the final position.
void TestPerfPageGeometry::clippedRenderCatchesUpWithScrollDuringIt() {
    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const QString path = dir.filePath(QStringLiteral("one.pdf"));
    QVERIFY(writeDensePdf(path, 1));
    PdfiumDocument::OpenError err = PdfiumDocument::OpenError::None;
    auto pdf = PdfiumDocument::open(path, QString(), &err);
    QVERIFY(pdf);

    const auto settle = [](PageView &v) {
        QVERIFY(QTest::qWaitFor([&] { return !v.hasPendingRenders(); }, 20000));
        QCoreApplication::processEvents();
    };
    const auto shown = [&](PageView &v) {
        v.resize(800, 600);
        v.setDocument(pdf);
        v.setZoomFactor(8.0); // ~4900 x 6300 px: clipped
        v.show();
        QVERIFY(QTest::qWaitForWindowExposed(&v));
        settle(v);
    };

    PageView view;
    shown(view);
    QScrollBar *bar = view.verticalScrollBar();
    const int step = view.viewport()->height() * 2;
    bar->setValue(bar->value() + step); // starts a clipped render
    bar->setValue(bar->value() + step); // while that one is in flight
    const int finalValue = bar->value();
    settle(view);
    QTest::qWait(50);
    settle(view);

    PageView reference;
    shown(reference);
    reference.verticalScrollBar()->setValue(finalValue);
    settle(reference);

    const QImage got = view.viewport()->grab().toImage();
    const QImage want = reference.viewport()->grab().toImage();
    QCOMPARE(got.size(), want.size());
    QVERIFY2(got == want, "the viewport shows blank where the page should be");
}
