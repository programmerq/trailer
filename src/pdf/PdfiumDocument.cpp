#include "PdfiumDocument.h"

#include <QCoreApplication>
#include <QFile>
#include <QIODevice>
#include <QThread>

#include <fpdf_doc.h>
#include <fpdf_progressive.h>
#include <fpdf_text.h>
#include <fpdfview.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <mutex>

namespace trailer {

namespace {

std::atomic<qint64> s_engineCalls{0};
std::atomic<qint64> s_guiEngineCalls{0};

// The one lock around PDFium. `s_wanted` counts foreground threads waiting
// for it (the GUI thread, the page renderer), so a yieldable render can give
// the engine up as soon as one of them asks. Background work (search) is not
// counted, so a render never yields to it, and it waits for `s_wanted` to
// drain before taking the lock, so it never cuts in front of a visible page:
// a foreground caller waits for at most the one page a search is on.
std::mutex s_engineMutex;
std::atomic<int> s_wanted{0};
std::mutex s_idleMutex;
std::condition_variable s_idle; // s_wanted reached 0

void initLibraryOnce() {
    static std::once_flag once;
    std::call_once(once, [] {
        FPDF_LIBRARY_CONFIG config{};
        config.version = 2;
        config.m_pUserFontPaths = nullptr;
        config.m_pIsolate = nullptr;
        config.m_v8EmbedderSlot = 0;
        FPDF_InitLibraryWithConfig(&config);
    });
}

bool onGuiThread() {
    const QCoreApplication *app = QCoreApplication::instance();
    return app && QThread::currentThread() == app->thread();
}

class EngineLock {
  public:
    explicit EngineLock(PdfiumDocument::Priority priority = PdfiumDocument::Priority::Normal) {
        initLibraryOnce();
        if (priority == PdfiumDocument::Priority::Background) {
            for (;;) {
                {
                    std::unique_lock<std::mutex> idle(s_idleMutex);
                    s_idle.wait(idle, [] { return s_wanted.load(std::memory_order_acquire) == 0; });
                }
                m_lock = std::unique_lock<std::mutex>(s_engineMutex);
                if (s_wanted.load(std::memory_order_acquire) == 0)
                    break;
                m_lock.unlock(); // someone in front arrived meanwhile
            }
        } else {
            s_wanted.fetch_add(1, std::memory_order_acq_rel);
            m_lock = std::unique_lock<std::mutex>(s_engineMutex);
            if (s_wanted.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> idle(s_idleMutex);
                s_idle.notify_all();
            }
        }
        s_engineCalls.fetch_add(1, std::memory_order_relaxed);
        if (onGuiThread())
            s_guiEngineCalls.fetch_add(1, std::memory_order_relaxed);
    }

  private:
    std::unique_lock<std::mutex> m_lock;
};

QString fromUtf16(const unsigned short *s, int n) {
    return QString::fromUtf16(reinterpret_cast<const char16_t *>(s), n);
}

// A loaded page and, on demand, its text page. Closed on scope exit.
struct PageHandle {
    FPDF_PAGE page = nullptr;
    FPDF_TEXTPAGE text = nullptr;
    PageHandle(FPDF_DOCUMENT doc, int index) : page(doc ? FPDF_LoadPage(doc, index) : nullptr) {}
    ~PageHandle() {
        if (text)
            FPDFText_ClosePage(text);
        if (page)
            FPDF_ClosePage(page);
    }
    FPDF_TEXTPAGE textPage() {
        if (!text && page)
            text = FPDFText_LoadPage(page);
        return text;
    }
    PageHandle(const PageHandle &) = delete;
    PageHandle &operator=(const PageHandle &) = delete;
};

QString textRange(FPDF_TEXTPAGE tp, int start, int count) {
    if (count <= 0)
        return {};
    std::vector<unsigned short> buf(static_cast<size_t>(count) + 1, 0);
    const int written = FPDFText_GetText(tp, start, count, buf.data());
    // `written` includes the terminating NUL.
    return fromUtf16(buf.data(), std::max(0, written - 1));
}

// Page space (PDF user space: /CropBox origin, y up, before /Rotate) to the
// view's top-left point space of the page as displayed (after /Rotate, sized
// as pageSize()), and back. PDFium's own display matrix does the work, so
// rotation and a non-zero CropBox origin come out as the render draws them.
struct PageXform {
    double ox = 0, oy = 0; // view point of page (0,0)
    double xx = 1, xy = 0; // view delta per page-x unit
    double yx = 0, yy = -1; // view delta per page-y unit
    explicit PageXform(FPDF_PAGE page) {
        // FPDF_PageToDevice rounds to whole device pixels, so map onto a
        // device kScale times the point size and divide back out.
        constexpr double kScale = 1024.0;
        constexpr double kStep = 1000.0;
        const double w = FPDF_GetPageWidthF(page);
        const double h = FPDF_GetPageHeightF(page);
        const int dw = static_cast<int>(std::lround(w * kScale));
        const int dh = static_cast<int>(std::lround(h * kScale));
        auto map = [&](double px, double py, double *vx, double *vy) {
            int dx = 0, dy = 0;
            FPDF_PageToDevice(page, 0, 0, dw, dh, 0, px, py, &dx, &dy);
            *vx = dx / kScale;
            *vy = dy / kScale;
        };
        double ax = 0, ay = 0, bx = 0, by = 0;
        map(0, 0, &ox, &oy);
        map(kStep, 0, &ax, &ay);
        map(0, kStep, &bx, &by);
        xx = (ax - ox) / kStep;
        xy = (ay - oy) / kStep;
        yx = (bx - ox) / kStep;
        yy = (by - oy) / kStep;
    }
    QPointF toView(double px, double py) const {
        return {ox + px * xx + py * yx, oy + px * xy + py * yy};
    }
    void toPage(QPointF v, double *px, double *py) const {
        const double det = xx * yy - yx * xy;
        const double dx = v.x() - ox, dy = v.y() - oy;
        *px = (dx * yy - dy * yx) / det;
        *py = (dy * xx - dx * xy) / det;
    }
};

std::vector<QRectF> rangeRects(FPDF_TEXTPAGE tp, int start, int count, const PageXform &xf) {
    std::vector<QRectF> out;
    const int n = FPDFText_CountRects(tp, start, count);
    out.reserve(static_cast<size_t>(std::max(0, n)));
    for (int i = 0; i < n; ++i) {
        double l = 0, t = 0, r = 0, b = 0;
        if (FPDFText_GetRect(tp, i, &l, &t, &r, &b))
            out.push_back(QRectF(xf.toView(l, t), xf.toView(r, b)).normalized());
    }
    return out;
}

struct PauseState {
    IFSDK_PAUSE pause;
    const std::atomic<bool> *cancel;
};

FPDF_BOOL needToPause(IFSDK_PAUSE *p) {
    auto *s = reinterpret_cast<PauseState *>(p);
    if (s->cancel && s->cancel->load(std::memory_order_relaxed))
        return true;
    return s_wanted.load(std::memory_order_relaxed) > 0;
}

} // namespace

struct PdfiumDocument::Source {
    std::unique_ptr<QIODevice> device;
    FPDF_FILEACCESS access{};

    static int getBlock(void *param, unsigned long pos, unsigned char *buf, unsigned long size) {
        auto *self = static_cast<Source *>(param);
        QIODevice *d = self->device.get();
        if (!d || !d->seek(static_cast<qint64>(pos)))
            return 0;
        qint64 done = 0;
        while (done < static_cast<qint64>(size)) {
            const qint64 got =
                d->read(reinterpret_cast<char *>(buf) + done, static_cast<qint64>(size) - done);
            if (got <= 0)
                return 0;
            done += got;
        }
        return 1;
    }
};

std::shared_ptr<PdfiumDocument> PdfiumDocument::open(const QString &path, const QString &password,
                                                     OpenError *error,
                                                     std::unique_ptr<QIODevice> device) {
    auto fail = [error](OpenError e) {
        if (error)
            *error = e;
        return std::shared_ptr<PdfiumDocument>();
    };
    if (!device)
        device = std::make_unique<QFile>(path);
    if (!device->isOpen() && !device->open(QIODevice::ReadOnly))
        return fail(OpenError::File);
    if (device->size() <= 0)
        return fail(OpenError::Format);

    std::shared_ptr<PdfiumDocument> self(new PdfiumDocument());
    self->m_source = std::make_unique<Source>();
    self->m_source->device = std::move(device);
    self->m_source->access.m_FileLen = static_cast<unsigned long>(self->m_source->device->size());
    self->m_source->access.m_GetBlock = &Source::getBlock;
    self->m_source->access.m_Param = self->m_source.get();

    EngineLock lock;
    const QByteArray pw = password.toUtf8();
    FPDF_DOCUMENT doc =
        FPDF_LoadCustomDocument(&self->m_source->access, pw.isEmpty() ? nullptr : pw.constData());
    if (!doc) {
        switch (FPDF_GetLastError()) {
        case FPDF_ERR_FILE:
            return fail(OpenError::File);
        case FPDF_ERR_FORMAT:
            return fail(OpenError::Format);
        case FPDF_ERR_PASSWORD:
            return fail(OpenError::Password);
        case FPDF_ERR_SECURITY:
            return fail(OpenError::Security);
        default:
            return fail(OpenError::Unknown);
        }
    }
    self->m_doc = doc;
    const int n = std::max(0, FPDF_GetPageCount(doc));
    self->m_sizes.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        FS_SIZEF sz{0, 0};
        FPDF_GetPageSizeByIndexF(doc, i, &sz);
        self->m_sizes.emplace_back(sz.width, sz.height);
    }
    if (error)
        *error = OpenError::None;
    return self;
}

PdfiumDocument::~PdfiumDocument() { close(); }

void PdfiumDocument::close() {
    // Page sizes stay readable (other threads may hold this object); the
    // engine document and the file handle go, under the engine lock that
    // every reader takes before touching them.
    EngineLock lock;
    if (m_doc)
        FPDF_CloseDocument(static_cast<FPDF_DOCUMENT>(m_doc));
    m_doc = nullptr;
    m_source.reset();
}

QSizeF PdfiumDocument::pageSize(int page) const {
    if (page < 0 || page >= pageCount())
        return {};
    return m_sizes[static_cast<size_t>(page)];
}

QImage PdfiumDocument::render(int page, QSize fullSize, QRect clip, int flags, bool yieldable,
                              const std::atomic<bool> *cancel, bool *interrupted) const {
    if (interrupted)
        *interrupted = false;
    if (page < 0 || page >= pageCount() || fullSize.isEmpty())
        return {};
    if (clip.isEmpty())
        clip = QRect(QPoint(0, 0), fullSize);
    if (clip.width() <= 0 || clip.height() <= 0)
        return {};
    QImage img(clip.size(), QImage::Format_RGB32);
    if (img.isNull())
        return {};

    EngineLock lock;
    if (!m_doc)
        return {};
    if (cancel && cancel->load(std::memory_order_relaxed)) {
        if (interrupted)
            *interrupted = true;
        return {};
    }
    PageHandle ph(static_cast<FPDF_DOCUMENT>(m_doc), page);
    if (!ph.page)
        return {};
    FPDF_BITMAP bm = FPDFBitmap_CreateEx(img.width(), img.height(), FPDFBitmap_BGRx, img.bits(),
                                         static_cast<int>(img.bytesPerLine()));
    if (!bm)
        return {};
    FPDFBitmap_FillRect(bm, 0, 0, img.width(), img.height(), 0xFFFFFFFF);
    const int fl = (flags & Annotations) ? FPDF_ANNOT : 0;
    bool gaveUp = false;
    if (!yieldable) {
        FPDF_RenderPageBitmap(bm, ph.page, -clip.x(), -clip.y(), fullSize.width(),
                              fullSize.height(), 0, fl);
    } else {
        PauseState ps{{1, &needToPause, nullptr}, cancel};
        int status = FPDF_RenderPageBitmap_Start(bm, ph.page, -clip.x(), -clip.y(),
                                                 fullSize.width(), fullSize.height(), 0, fl,
                                                 &ps.pause);
        // A pause only ever means "someone else wants the engine" or
        // "cancelled": abandon rather than resume, and let the caller retry.
        gaveUp = (status == FPDF_RENDER_TOBECONTINUED);
        FPDF_RenderPage_Close(ph.page);
    }
    FPDFBitmap_Destroy(bm);
    if (gaveUp) {
        if (interrupted)
            *interrupted = true;
        return {};
    }
    return img;
}

PdfiumDocument::TextSpan PdfiumDocument::selection(int page, QPointF start, QPointF end) const {
    TextSpan out;
    if (page < 0 || page >= pageCount())
        return out;
    EngineLock lock;
    if (!m_doc)
        return out;
    PageHandle ph(static_cast<FPDF_DOCUMENT>(m_doc), page);
    FPDF_TEXTPAGE tp = ph.textPage();
    if (!tp)
        return out;
    const double w = FPDF_GetPageWidthF(ph.page);
    const double h = FPDF_GetPageHeightF(ph.page);
    const PageXform xf(ph.page);
    double sx = 0, sy = 0, ex = 0, ey = 0;
    xf.toPage(start, &sx, &sy);
    xf.toPage(end, &ex, &ey);
    // Tolerance of a whole page: the nearest character wins, as in QtPdf.
    const double tol = std::max(w, h);
    int a = FPDFText_GetCharIndexAtPos(tp, sx, sy, tol, tol);
    int b = FPDFText_GetCharIndexAtPos(tp, ex, ey, tol, tol);
    if (a < 0 || b < 0 || a == b)
        return out;
    if (a > b)
        std::swap(a, b);
    const int count = b - a + 1;
    out.text = textRange(tp, a, count);
    out.rects = rangeRects(tp, a, count, xf);
    for (const QRectF &r : out.rects)
        out.bounds |= r;
    out.valid = true;
    return out;
}

PdfiumDocument::TextSpan PdfiumDocument::textAt(int page, int start, int count) const {
    TextSpan out;
    if (page < 0 || page >= pageCount() || start < 0 || count <= 0)
        return out;
    EngineLock lock;
    if (!m_doc)
        return out;
    PageHandle ph(static_cast<FPDF_DOCUMENT>(m_doc), page);
    FPDF_TEXTPAGE tp = ph.textPage();
    if (!tp || start >= FPDFText_CountChars(tp))
        return out;
    const PageXform xf(ph.page);
    out.text = textRange(tp, start, count);
    out.rects = rangeRects(tp, start, count, xf);
    for (const QRectF &r : out.rects)
        out.bounds |= r;
    out.valid = true;
    return out;
}

QString PdfiumDocument::pageText(int page) const {
    if (page < 0 || page >= pageCount())
        return {};
    EngineLock lock;
    if (!m_doc)
        return {};
    PageHandle ph(static_cast<FPDF_DOCUMENT>(m_doc), page);
    FPDF_TEXTPAGE tp = ph.textPage();
    if (!tp)
        return {};
    return textRange(tp, 0, FPDFText_CountChars(tp));
}

std::vector<PdfiumDocument::TextLine> PdfiumDocument::textLines(int page) const {
    std::vector<TextLine> out;
    if (page < 0 || page >= pageCount())
        return out;
    EngineLock lock;
    if (!m_doc)
        return out;
    PageHandle ph(static_cast<FPDF_DOCUMENT>(m_doc), page);
    FPDF_TEXTPAGE tp = ph.textPage();
    if (!tp)
        return out;
    const PageXform xf(ph.page);
    const int n = FPDFText_CountChars(tp);
    const QString t = textRange(tp, 0, n);
    const int len = static_cast<int>(t.size());
    int i = 0;
    while (i < len) {
        if (t[i] == QLatin1Char('\r') || t[i] == QLatin1Char('\n')) {
            ++i;
            continue;
        }
        const int s = i;
        while (i < len && t[i] != QLatin1Char('\r') && t[i] != QLatin1Char('\n'))
            ++i;
        const QString lineText = t.mid(s, i - s);
        if (lineText.trimmed().isEmpty())
            continue;
        QRectF u;
        for (const QRectF &r : rangeRects(tp, s, i - s, xf))
            u |= r;
        if (!u.isEmpty())
            out.push_back({lineText, u});
    }
    return out;
}

std::vector<std::vector<QRectF>> PdfiumDocument::search(int page, const QString &query,
                                                        Priority priority) const {
    std::vector<std::vector<QRectF>> out;
    if (query.isEmpty() || page < 0 || page >= pageCount())
        return out;
    EngineLock lock(priority);
    if (!m_doc)
        return out;
    PageHandle ph(static_cast<FPDF_DOCUMENT>(m_doc), page);
    FPDF_TEXTPAGE tp = ph.textPage();
    if (!tp)
        return out;
    const PageXform xf(ph.page);
    std::u16string q(reinterpret_cast<const char16_t *>(query.utf16()),
                     static_cast<size_t>(query.size()));
    q.push_back(u'\0');
    FPDF_SCHHANDLE sh =
        FPDFText_FindStart(tp, reinterpret_cast<FPDF_WIDESTRING>(q.data()), 0, 0);
    if (!sh)
        return out;
    while (FPDFText_FindNext(sh)) {
        const int idx = FPDFText_GetSchResultIndex(sh);
        const int cnt = FPDFText_GetSchCount(sh);
        std::vector<QRectF> rects = rangeRects(tp, idx, cnt, xf);
        if (!rects.empty())
            out.push_back(std::move(rects));
    }
    FPDFText_FindClose(sh);
    return out;
}

std::vector<PdfiumDocument::OutlineNode> PdfiumDocument::outline() const {
    std::vector<OutlineNode> out;
    EngineLock lock;
    if (!m_doc)
        return out;
    auto doc = static_cast<FPDF_DOCUMENT>(m_doc);
    // Malformed outlines can loop; bound the walk.
    int budget = 100000;
    std::function<void(FPDF_BOOKMARK, std::vector<OutlineNode> &, int)> walk =
        [&](FPDF_BOOKMARK parent, std::vector<OutlineNode> &into, int depth) {
            if (depth > 64)
                return;
            for (FPDF_BOOKMARK bm = FPDFBookmark_GetFirstChild(doc, parent); bm && budget-- > 0;
                 bm = FPDFBookmark_GetNextSibling(doc, bm)) {
                OutlineNode node;
                const unsigned long bytes = FPDFBookmark_GetTitle(bm, nullptr, 0);
                if (bytes > 2) {
                    std::vector<unsigned short> buf(bytes / 2, 0);
                    FPDFBookmark_GetTitle(bm, buf.data(), bytes);
                    node.title = fromUtf16(buf.data(), static_cast<int>(bytes / 2) - 1);
                }
                FPDF_DEST dest = FPDFBookmark_GetDest(doc, bm);
                if (!dest) {
                    if (FPDF_ACTION action = FPDFBookmark_GetAction(bm))
                        dest = FPDFAction_GetDest(doc, action);
                }
                node.page = dest ? FPDFDest_GetDestPageIndex(doc, dest) : -1;
                walk(bm, node.children, depth + 1);
                into.push_back(std::move(node));
            }
        };
    walk(nullptr, out, 0);
    return out;
}

qint64 PdfiumDocument::engineCalls() { return s_engineCalls.load(std::memory_order_relaxed); }

qint64 PdfiumDocument::guiThreadEngineCalls() {
    return s_guiEngineCalls.load(std::memory_order_relaxed);
}

void PdfiumDocument::resetEngineCallCounts() {
    s_engineCalls.store(0, std::memory_order_relaxed);
    s_guiEngineCalls.store(0, std::memory_order_relaxed);
}

} // namespace trailer
