#pragma once

// Trailer's only door to the PDF engine. Everything that reads a PDF for
// display (rendering, page sizes, text, search, outline) goes through this
// class; qpdf (PdfEditor) still owns structural edits and saving.
//
// PDFium is not thread-safe, so every call into it holds one process-wide
// lock (PdfiumLock in the .cpp). A render running on a worker yields that lock
// as soon as another thread asks for it: the render is abandoned and the
// caller retries it (see render()'s `interrupted`). That keeps a selection
// drag or a sidebar thumbnail from waiting behind a slow page. Background
// calls (Priority::Background: search) go behind every other caller.
//
// Page geometry is in points of the page as displayed: top-left origin, y
// growing down, after /Rotate and relative to the /CropBox, which is how
// QtPdf reported it too. Page sizes honour /Rotate (FPDF_GetPageSizeByIndexF);
// text rectangles and hit points go through PDFium's display matrix
// (FPDF_PageToDevice), so they land on the rendered ink at any rotation.

#include <QImage>
#include <QPointF>
#include <QRectF>
#include <QSizeF>
#include <QString>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

class QIODevice;

namespace trailer {

class PdfiumDocument {
  public:
    enum class OpenError { None, File, Format, Password, Security, Unknown };

    // Opens `path` (or, when `device` is given, reads through it and takes
    // ownership of it). Reads the cross-reference table and every page's
    // size; call it off the GUI thread.
    static std::shared_ptr<PdfiumDocument> open(const QString &path, const QString &password,
                                                OpenError *error,
                                                std::unique_ptr<QIODevice> device = nullptr);
    ~PdfiumDocument();
    PdfiumDocument(const PdfiumDocument &) = delete;
    PdfiumDocument &operator=(const PdfiumDocument &) = delete;

    // Closes the engine document and the file handle now (a save renames
    // over the file, which Windows refuses while it is open). Page sizes stay
    // readable; renders, text and search return nothing afterwards.
    void close();
    bool isOpen() const { return m_doc != nullptr; }

    // Cached at open: no engine call.
    int pageCount() const { return static_cast<int>(m_sizes.size()); }
    QSizeF pageSize(int page) const;
    const std::vector<QSizeF> &pageSizes() const { return m_sizes; }

    enum RenderFlag { NoFlags = 0, Annotations = 1 };
    // Renders `page` scaled to `fullSize` device pixels, keeping only `clip`
    // of it (the whole page when `clip` is empty). Opaque white paper.
    // With `yieldable`, the render gives way when another thread wants the
    // engine or `*cancel` turns true; it then returns a null image and sets
    // `*interrupted`, and the caller decides whether to retry.
    QImage render(int page, QSize fullSize, QRect clip = {}, int flags = NoFlags,
                  bool yieldable = false, const std::atomic<bool> *cancel = nullptr,
                  bool *interrupted = nullptr) const;

    struct TextSpan {
        QString text;
        std::vector<QRectF> rects;
        QRectF bounds;
        bool valid = false;
    };
    // Text between the characters nearest `start` and `end` (QtPdf's
    // getSelection), its line rectangles and their hull.
    TextSpan selection(int page, QPointF start, QPointF end) const;
    // `count` characters from character `start` of the page's text.
    TextSpan textAt(int page, int start, int count) const;
    // The page's text, in reading order as PDFium extracts it.
    QString pageText(int page) const;
    struct TextLine {
        QString text;
        QRectF rect;
    };
    // One entry per CR/LF-separated line of pageText(), with its bounds.
    std::vector<TextLine> textLines(int page) const;

    // Who waits for whom on the engine lock: Background calls take it only
    // when no Normal caller wants it, and renders don't yield to them.
    enum class Priority { Normal, Background };

    // Case-insensitive matches of `query` on `page`: one rectangle list per
    // match, in reading order. A whole-document search passes Background.
    std::vector<std::vector<QRectF>> search(int page, const QString &query,
                                            Priority priority = Priority::Normal) const;

    struct OutlineNode {
        QString title;
        int page = -1;
        std::vector<OutlineNode> children;
    };
    std::vector<OutlineNode> outline() const;

    // Engine calls made by this process, for the counting perf tests: every
    // locked entry into PDFium bumps it. `guiThread` counts only those made
    // on the GUI thread.
    static qint64 engineCalls();
    static qint64 guiThreadEngineCalls();
    static void resetEngineCallCounts();

  private:
    PdfiumDocument() = default;
    struct Source;
    std::unique_ptr<Source> m_source;
    void *m_doc = nullptr; // FPDF_DOCUMENT
    std::vector<QSizeF> m_sizes;
};

} // namespace trailer
