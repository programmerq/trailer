#include "PdfAdapter.h"

#include "ui/AnnotationOverlay.h"
#include "ui/FormOverlay.h"
#include "ui/SelectableTextLayer.h"
#include "pdf/PdfiumDocument.h"
#include "ui/PageView.h"
#include "util/DocumentSurroundColor.h"
#include "util/TempPath.h"

#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QEventLoop>
#include <QFutureWatcher>
#include <QInputDialog>
#include <QLineEdit>
#include <QObject>
#include <QResizeEvent>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QKeyEvent>
#include <QLabel>
#include <QPageLayout>
#include <QPageSize>
#include <QPainter>
#include <QPrintDialog>
#include <QPrinter>
#include <QScreen>
#include <QScrollBar>
#include <QStandardItemModel>
#include <QSizeF>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>
#include <QtConcurrent>

#include <algorithm>
#include <cmath>

namespace trailer {

namespace {
// ~25% per zoom-in / zoom-out tap. Kept in sync with ImageAdapter's
// kZoomStep so image and PDF zooming feel identical; raised from 1.1
// (10%) as the finer step felt too sluggish. See ImageAdapter.cpp for
// the fuller rationale.
constexpr double kZoomStep = 1.25;
constexpr double kZoomMin = 0.10;
constexpr double kZoomMax = 16.0;
// DPI at which pages are rasterised for OCR (renderPageForOcr). A 144-DPI
// raster of a US-letter page is ~1224×1584 — above PP-OCRv3's stride
// threshold, below the memory cost of 300 DPI on long PDFs. Shared with
// ocrSourceToDocScale() so the OCR→point scale always tracks it (range
// tried: 96 too coarse for 8pt scans, 300 blows memory on long docs).
constexpr double kOcrRenderDpi = 144.0;

// Item-data role of the outline model holding an entry's 0-based page.
constexpr int kOutlinePageRole = Qt::UserRole + 1;
// Pages searched between two posts of results to the GUI thread.
constexpr int kSearchBatchPages = 32;
} // namespace

// Test-only device factory for the background document open (see the header).
// Read on the GUI thread at startDocOpen() and copied by value into the worker
// lambda, so the worker never touches this static concurrently with a setter.
PdfDocument::LoadDeviceFactory PdfDocument::s_loadDeviceFactory;


QSizeF PdfDocument::pagePoints(int page) const {
    // Sizes were read once, on the open worker; this is a vector lookup.
    return m_doc ? m_doc->pageSize(page) : QSizeF();
}

void PdfDocument::adoptEngineDocument(std::shared_ptr<PdfiumDocument> doc) {
    // Close the old one now, not when its last holder (a render job) lets go:
    // its file may be a preview about to be deleted, or the user's file about
    // to be renamed over, and Windows refuses both while it is open.
    if (m_doc && m_doc != doc)
        m_doc->close();
    m_doc = std::move(doc);
    m_outlineModel.reset();
    if (m_view)
        m_view->setDocument(m_doc);
    // Matches from the old page graph would point at the wrong pages.
    if (!m_searchQuery.isEmpty())
        startSearch();
}

void PdfDocument::setLoadDeviceFactoryForTesting(LoadDeviceFactory factory) {
    s_loadDeviceFactory = std::move(factory);
}

PdfDocument::PdfDocument(QString path)
    : m_path(std::move(path)), m_editor(std::make_shared<PdfEditor>()) {
    // The engine open (cross-reference parse and page sizes) runs on a worker
    // kicked here, not
    // on the GUI thread. The ctor does NOT block: m_doc stays null and
    // m_valid/m_needsPassword stay unknown until a consumer forces the adopt
    // via ensureDocLoaded() (pageCount / needsPassword / createView), at which
    // point the file reads have already happened off the GUI thread.
    //
    // The qpdf processFile parse (m_editor->load) and the all-pages annotation
    // sweep (readAnnotations) also do NOT run here — they run on the separate
    // startBackgroundLoad() worker; the sync edit/save paths fall back to an
    // inline parse via ensureEditorLoaded().
    startDocOpen();
    // Record the on-disk identity we opened so the save-time conflict guard
    // and the ExternalChangeMonitor can distinguish a later external write
    // from our own. Independent of the engine open.
    captureFileBaseline();
}

void PdfDocument::startDocOpen() {
    if (m_docOpenStarted)
        return;
    m_docOpenStarted = true;
    // Value copies for the worker — it must share NOTHING with this object.
    const QString path = m_path;
    LoadDeviceFactory factory = s_loadDeviceFactory; // usually null
    m_docOpenWatcher = std::make_unique<QFutureWatcher<DocOpenResult>>();
    // Context = qApp (a GUI-thread QObject that outlives the run); the finished
    // slot runs on the GUI thread and adopts the result. If this document is
    // destroyed first, ~PdfDocument resets the watcher, disconnecting the
    // pending signal before the captured `this` can dangle.
    QObject::connect(m_docOpenWatcher.get(), &QFutureWatcherBase::finished,
                     QCoreApplication::instance(), [this]() { onDocOpenFinished(); });
    m_docOpenWatcher->setFuture(QtConcurrent::run([path, factory]() -> DocOpenResult {
        DocOpenResult r;
        // The engine open reads the cross-reference table and every page's
        // size here, on the worker, so none of it lands on the GUI thread.
        // The test seam supplies an instrumented device to observe that.
        std::unique_ptr<QIODevice> device;
        if (factory)
            device.reset(factory(path));
        PdfiumDocument::OpenError error = PdfiumDocument::OpenError::Unknown;
        r.doc = PdfiumDocument::open(path, QString(), &error, std::move(device));
        // Password-gated PDFs are a recoverable load failure: PdfAdapter::open
        // prompts and calls unlock(). Everything else stays permanently invalid.
        r.needsPassword = (error == PdfiumDocument::OpenError::Password);
        return r;
    }));
}

void PdfDocument::onDocOpenFinished() { adoptDocOpenResult(); }

void PdfDocument::adoptDocOpenResult() {
    if (!m_docOpenWatcher)
        return; // already drained/adopted (or never started)
    // Detach + delete via the event loop so we never free the watcher from
    // inside its own finished emission, and so a later finished signal (after a
    // sync ensureDocLoaded already drained here) is a no-op via this guard.
    QFutureWatcher<DocOpenResult> *watcher = m_docOpenWatcher.release();
    watcher->deleteLater();
    const DocOpenResult r = watcher->future().result();

    m_doc = r.doc;
    m_valid = r.doc != nullptr;
    m_needsPassword = r.needsPassword;
    m_docLoaded = true;

    // If createView already returned a "Loading…" placeholder container, swap in
    // the real view now that m_doc exists. In the common interactive path
    // pageCount()/needsPassword() force this adopt before createView runs, so no
    // placeholder was created and this is a no-op.
    if (m_viewContainer && !m_view) {
        QLayout *layout = m_viewContainer->layout();
        if (m_placeholder) {
            layout->removeWidget(m_placeholder);
            m_placeholder->deleteLater();
            m_placeholder = nullptr;
        }
        layout->addWidget(buildRealView(m_viewContainer));
    }
}

void PdfDocument::ensureDocLoaded() {
    if (m_docLoaded)
        return;
    if (!m_docOpenStarted)
        startDocOpen();
    if (m_docOpenWatcher) {
        // waitForFinished() blocks the caller but does NOT spin the event loop,
        // so it cannot re-enter this object or fire the queued finished slot
        // mid-wait; the reads still happened on the worker. Mirrors
        // ensureEditorLoaded()/ensureAnnotationsLoadedSync().
        m_docOpenWatcher->future().waitForFinished();
        adoptDocOpenResult();
    }
}

void PdfDocument::ensureEditorLoaded() const {
    if (m_editorLoaded || !m_valid)
        return;
    // If the background load is in flight, BLOCK for the worker and adopt the
    // editor it parsed rather than parsing a second one on the GUI thread.
    // This is the mid-load edit/save path — brief and rare (in the shipping
    // app the load is kicked at view-attach and has usually long since
    // completed). Safe: the worker is isolated and waitForFinished() does not
    // spin the event loop, so it cannot re-enter or deadlock; the adopt is
    // idempotent (released-watcher guard), so it never double-adopts. Called
    // through const_cast because this const probe drives the lazy work.
    if (m_backgroundLoadStarted && m_backgroundWatcher) {
        m_backgroundWatcher->future().waitForFinished();
        const_cast<PdfDocument *>(this)->adoptBackgroundLoadResult();
        if (m_editorLoaded)
            return;
        // Fell through: the worker produced no valid editor (e.g. a load
        // failure). Drop to the inline parse below as a last resort.
    }
    // Mark loaded up front so a failed/again call doesn't re-run the
    // expensive parse; a locked doc (handled by the !m_valid guard above)
    // stays un-flagged so a later unlock() can still load it.
    m_editorLoaded = true;
    m_editor->load(m_path);
    // Re-apply the unlock the user already performed on the viewer side
    // so editing / annotation round-tripping work on encrypted docs.
    if (m_editor->isEncrypted() && !m_password.isEmpty()) {
        m_editor->unlock(m_password);
        // The GUI editor is now unlocked. If the background load has already
        // captured its own copy of the password, drop the remembered plaintext
        // rather than retain it for the doc lifetime (whichever of these two
        // consumers runs second clears it).
        if (m_backgroundLoadStarted)
            m_password.clear();
    }
}

void PdfDocument::ensureAnnotationHooksWired() {
    if (m_annotationHooksWired || !m_valid)
        return;
    m_annotationHooksWired = true;
    // Wire the store's modified / history mirrors SYNCHRONOUSLY the instant
    // the store is first handed out, so any user annotation edit — including
    // one made while the background sweep is still in flight — is tracked.
    // The bulk background populate is committed via AnnotationStore::addBatch
    // (which pushes no undo frame) under the m_suppressUndoLog guard, so it
    // never sets the dirty flag or logs an undo step. This preserves the
    // pre-async invariant (initial populate is never logged as a user edit)
    // without depending on the populate completing before the first edit.
    QObject::connect(&m_annotations, &AnnotationStore::changed, m_signalContext.get(), [this]() {
        if (!m_suppressUndoLog)
            m_annotationsModified = true;
    });
    // Pre-edit hook: BEFORE the store records the snapshot for the FIRST user
    // edit, force the deferred off-thread sweep to commit so the loaded file
    // annotations are the baseline that undo reverts to. Without this, an edit
    // made during the async load window snapshots the still-empty pre-load
    // state, and a later undo would wipe every file annotation once addBatch
    // has appended them (BLOCKER B1). ensureAnnotationsLoadedSync() is
    // idempotent (no-ops once loaded) and safe to call here: it is never
    // reached from within the load's own finished slot, and the baseline
    // commit uses addBatch (no pushHistory), so it cannot re-enter this hook.
    m_annotations.setPreEditHook([this]() { ensureAnnotationsLoadedSync(); });
    connectAnnotationHistory();
}

void PdfDocument::startBackgroundLoad() {
    ensureAnnotationHooksWired();
    if (m_annotationsLoaded || m_backgroundLoadStarted || !m_valid)
        return;
    m_backgroundLoadStarted = true;
    // Capture value copies for the worker; it must share NOTHING with this
    // object or the GUI-thread m_editor (qpdf's QPDF is not safe for
    // concurrent access — even reads mutate its lazy object cache).
    const QString path = m_path;
    const QString password = m_password;
    m_backgroundWatcher = std::make_unique<QFutureWatcher<BackgroundLoadResult>>();
    // Context = m_signalContext (a GUI-thread QObject); the finished slot runs
    // on the GUI thread and adopts the result.
    QObject::connect(m_backgroundWatcher.get(), &QFutureWatcherBase::finished, m_signalContext.get(),
                     [this]() { onBackgroundLoadFinished(); });
    m_backgroundWatcher->setFuture(QtConcurrent::run([path, password]() -> BackgroundLoadResult {
        // Keep the annotation sweep on a THROWAWAY qpdf
        // instance that is freed before we return, so the fully-resolved
        // ~GB annotation graph never sticks around in steady state — and
        // parse a SEPARATE, parse-only editor that we adopt as m_editor. Both
        // qpdf instances are fully isolated from this object and the GUI
        // editor. The PdfEditor instrumentation counters (parse / page-visit
        // / sweep-thread / parse-thread) tick on these worker instances,
        // which is exactly what the perf test observes.
        BackgroundLoadResult result;
        {
            // (1) Annotation sweep on a throwaway instance. Scoped so its
            // heavy object graph is released before we parse the adopt editor
            // — only one large qpdf is ever resident on the worker at a time.
            PdfEditor sweep;
            sweep.load(path);
            if (sweep.isEncrypted() && !password.isEmpty())
                sweep.unlock(password);
            result.annotations = sweep.readAnnotations();
        }
        // (2) Parse-only editor to adopt as m_editor, plus AcroForm presence.
        // Parse only — deliberately NOT swept for annotations, so the adopted
        // editor stays modest RSS (the sweep's graph was on the throwaway).
        auto editor = std::make_shared<PdfEditor>();
        editor->load(path);
        if (editor->isEncrypted() && !password.isEmpty())
            editor->unlock(password);
        result.hasFormFields = editor->isValid() && editor->hasFormFields();
        result.editor = std::move(editor);
        return result;
    }));
    // Secondary hardening: if the GUI editor is already loaded/unlocked, the
    // worker now holds the only copy of the password it needs, so drop the
    // remembered plaintext (whichever consumer runs second clears it).
    if (m_editorLoaded)
        m_password.clear();
}

void PdfDocument::onBackgroundLoadFinished() {
    adoptBackgroundLoadResult();
}

void PdfDocument::adoptBackgroundLoadResult() {
    if (!m_backgroundWatcher)
        return; // already drained/adopted (or never started)
    // Detach the watcher and delete it via the event loop so we never free it
    // from inside its own finished emission, and so a later finished signal
    // (after a sync-ensure already drained here) is a no-op via this guard.
    QFutureWatcher<BackgroundLoadResult> *watcher = m_backgroundWatcher.release();
    watcher->deleteLater();
    // takeResult() moves the result out (the ~GB annotation vector is never
    // copied). Called exactly once — the released-watcher guard above ensures
    // no second drain reaches here.
    BackgroundLoadResult result = watcher->future().takeResult();

    // Adopt the parse-only editor as m_editor — unless a sync ensureEditorLoaded
    // already parsed one on the GUI thread (mid-load edit). The guard is what
    // makes a mid-load edit correct: we keep the editor that already carries
    // the user's pending edit rather than clobbering it with the worker's.
    if (!m_editorLoaded && result.editor && result.editor->isValid()) {
        m_editor = std::move(result.editor);
        m_editorLoaded = true;
        m_hasFormFieldsCache = result.hasFormFields;
        // The worker held its own password copy; the adopted editor is already
        // unlocked, so drop the remembered plaintext.
        m_password.clear();
    }

    // Commit the annotation set unless a sync ensure (save/export/reduce)
    // already committed it while the worker was finishing.
    if (!m_annotationsLoaded)
        commitAnnotations(std::move(result.annotations));

    // Capabilities (forms) are now known: let MainWindow re-run its
    // forms-toolbar setup. Fires exactly once (this method drains once).
    m_capabilityNotifier.notifyChanged();
}

void PdfDocument::commitAnnotations(std::vector<Annotation> loaded) {
    m_annotationsLoaded = true;
    ensureAnnotationHooksWired();
    // Single batched populate: append the whole loaded set and emit exactly
    // ONE AnnotationStore::changed (coalesced overlay/sidebar/inspector
    // refresh). The suppress guard keeps that changed() from tripping the
    // dirty flag; addBatch pushes no undo frame, so the unified undo log is
    // untouched. If the user already made edits during the load window,
    // those frames/dirty state are preserved (this only appends).
    m_suppressUndoLog = true;
    m_annotations.addBatch(std::move(loaded));
    m_suppressUndoLog = false;
}

void PdfDocument::restoreAnnotationsFromDraft(const QList<Annotation> &annotations, bool dirty) {
    if (!m_valid)
        return;
    ensureAnnotationHooksWired();
    // The draft carried the COMPLETE in-memory annotation set (on-disk +
    // unsaved) captured at ⌥⌘Q. Mark the sweep as already satisfied so a
    // later annotations()/view-attach does NOT run the background sweep and
    // re-append the on-disk subset on top (which would duplicate every
    // saved annotation). Both flags are the "already loaded" guards
    // startBackgroundLoad()/ensureAnnotationsLoadedSync() consult.
    m_annotationsLoaded = true;
    m_backgroundLoadStarted = true;
    // Batch-populate under the suppress guard so the populate itself neither
    // trips the dirty flag nor logs an undo frame (same contract as the
    // deferred load's commit). We then set the modified flag explicitly so
    // the document returns exactly as dirty as it was at quit.
    std::vector<Annotation> items(annotations.begin(), annotations.end());
    m_suppressUndoLog = true;
    m_annotations.addBatch(std::move(items));
    m_suppressUndoLog = false;
    m_annotationsModified = dirty;
}

void PdfDocument::ensureAnnotationsLoadedSync() {
    if (m_annotationsLoaded || !m_valid)
        return;
    ensureAnnotationHooksWired();
    if (m_backgroundLoadStarted && m_backgroundWatcher) {
        // A background load is in flight — block for the worker, then adopt
        // its full result here (commits the annotation set AND adopts the
        // editor). Reached only by the synchronous write paths, which must
        // see the COMPLETE set. In the shipping app the load is kicked at
        // view-attach and has long since committed by the time any save runs,
        // so this wait is a safety net, not a hot path. It is never called
        // from within the watcher's own finished slot, so it cannot deadlock
        // (waitForFinished() does not spin the event loop), and adopt is
        // idempotent.
        m_backgroundWatcher->future().waitForFinished();
        adoptBackgroundLoadResult();
        if (m_annotationsLoaded)
            return;
        // Fell through (no valid commit) — drop to the inline path below.
    }
    // Never kicked (e.g. a document saved without ever being viewed): read
    // synchronously through the GUI-thread editor — the old inline path.
    m_backgroundLoadStarted = true;
    ensureEditorLoaded();
    commitAnnotations(m_editor->readAnnotations());
}

void PdfDocument::connectAnnotationHistory() {
    QObject::connect(&m_annotations, &AnnotationStore::historyPushed, m_signalContext.get(),
                     [this]() { onAnnotationHistoryPushed(); });
    QObject::connect(&m_annotations, &AnnotationStore::historyEvicted, m_signalContext.get(),
                     [this]() { onAnnotationHistoryEvicted(); });
}

void PdfDocument::onAnnotationHistoryPushed() {
    if (m_suppressUndoLog)
        return;
    // A new annotation edit (one frame, compound-coalesced):
    // record it in the unified log and invalidate all redo.
    m_undoLog.push_back(UndoSource::Annotation);
    m_redoLog.clear();
    m_pdfRedoStack.clear();
}

void PdfDocument::onAnnotationHistoryEvicted() {
    if (m_suppressUndoLog)
        return;
    // The store dropped its oldest frame to stay within its depth cap.
    // Drop the oldest Annotation entry from the chronological log so
    // the log's annotation count matches what the store can actually
    // undo — without this, undo-all past the cap dispatches to an
    // empty store (silent no-op) and pushes phantom redo entries.
    const auto it = std::find(m_undoLog.begin(), m_undoLog.end(), UndoSource::Annotation);
    if (it != m_undoLog.end()) {
        m_undoLog.erase(it);
    } else {
        qWarning("PdfDocument: AnnotationStore evicted an undo frame but the "
                 "chronological log holds no Annotation entry — log/store desync");
    }
}

bool PdfDocument::needsPassword() const {
    // The password-needed answer comes from the initial load; force it to
    // settle so PdfAdapter::open's prompt loop sees a definitive result.
    const_cast<PdfDocument *>(this)->ensureDocLoaded();
    return m_needsPassword;
}

bool PdfDocument::unlock(const QString &password) {
    ensureDocLoaded(); // m_doc + m_needsPassword must be definitive first
    if (m_valid)
        return true;
    if (!m_needsPassword)
        return false;

    // The open is fast once the cross-reference table is in the OS cache,
    // and the user is waiting on the password prompt anyway.
    PdfiumDocument::OpenError error = PdfiumDocument::OpenError::Unknown;
    std::shared_ptr<PdfiumDocument> doc = PdfiumDocument::open(m_path, password, &error);
    if (!doc) {
        // Wrong password or some other problem. Keep m_needsPassword
        // true only if it's still a password issue so the caller can
        // re-prompt; anything else becomes a hard failure.
        m_needsPassword = (error == PdfiumDocument::OpenError::Password);
        return false;
    }
    adoptEngineDocument(std::move(doc));

    m_valid = true;
    m_needsPassword = false;

    // Remember the password so the deferred editor load (and the background
    // worker's isolated editors) can re-unlock the qpdf side. Do NOT eagerly
    // load the editor or sweep annotations here — that synchronous
    // whole-document work is exactly the P0 hang this fix avoids (it now runs
    // lazily via ensureEditorLoaded / on a worker via startBackgroundLoad).
    m_password = password;
    return true;
}

PdfDocument::~PdfDocument() {
    // Detach any in-flight background load so its finished slot cannot fire on
    // a half-destroyed this. Dropping the watcher disconnects the pending
    // finished signal; the worker lambda captures only value copies and its own
    // local editors (the parsed editor is handed back only through the QFuture
    // result, which is discarded with the watcher), so it stays self-contained
    // as it winds down. We deliberately do NOT wait for the worker — closing a
    // tab mid-load must never re-freeze the GUI.
    m_backgroundWatcher.reset();
    // Queued search results and signal connections go with their context.
    m_searchContext.reset();
    if (m_searchCancel)
        m_searchCancel->store(true);
    m_signalContext.reset();

    // Same for the initial doc-open worker: we must not block teardown on it.
    // Its result owns the engine document through a shared_ptr, so an
    // unadopted open is freed with the future, wherever it finishes.
    m_docOpenWatcher.reset();

    // The view and its overlays belong to the enclosing DocumentView and can
    // outlive us; every connection that calls back into this object uses
    // m_signalContext (reset above) as its context, so none can fire now.
    // Detach the view from the engine document so it stops rendering it.
    if (m_view)
        m_view->setDocument(nullptr);
    // Close the engine document now: copies of it can outlive this object
    // (the open future's result stays with its watcher until deleteLater
    // runs, a render job may still hold it), and on Windows an open handle
    // keeps the user's file from being renamed over or deleted.
    if (m_doc)
        m_doc->close();
    m_valid = false;
    m_doc.reset();
}

QString PdfDocument::displayName() const {
    // A recovery-untitled doc (markUntitledForRecovery) has no on-disk home;
    // show a clean "Untitled" rather than an empty basename until the user
    // Saves it to a real path (mirrors ImageDocument::displayName).
    if (m_untitled)
        return QObject::tr("Untitled");
    return QFileInfo(m_path).fileName();
}

QString PdfDocument::filePath() const {
    return m_path;
}

bool PdfDocument::isValid() const {
    const_cast<PdfDocument *>(this)->ensureDocLoaded();
    return m_valid;
}

int PdfDocument::pageCount() const {
    // Force the deferred off-thread open to settle so the page count is
    // definitive (the reads already ran on the worker; this only waits).
    const_cast<PdfDocument *>(this)->ensureDocLoaded();
    return m_valid ? m_doc->pageCount() : 0;
}

QWidget *PdfDocument::createView(QWidget *parent) {
    if (m_docLoaded) {
        // Common path: the deferred off-thread open has already settled
        // (pageCount()/needsPassword() forced the adopt before the view is
        // built). Return the real PageView directly — no wrapper — so
        // callers can find it as the view itself.
        return buildRealView(parent);
    }
    // Async path: the initial engine open is genuinely still in flight
    // (e.g. createView called without a prior pageCount()). Return a container
    // showing an honest, self-describing "Loading…" placeholder — not a blank
    // pane, not fake content (it offers no control that cannot act) — and
    // swap in the real view when the worker finishes (adoptDocOpenResult →
    // buildRealView). We deliberately do NOT force ensureDocLoaded() here: that
    // would re-block the very read the worker just took off the GUI thread.
    auto *container = new QWidget(parent);
    auto *layout = new QVBoxLayout(container);
    layout->setContentsMargins(0, 0, 0, 0);
    m_viewContainer = container;
    auto *label = new QLabel(QObject::tr("Loading…"), container);
    label->setAlignment(Qt::AlignCenter);
    label->setObjectName(QStringLiteral("pdfLoadingPlaceholder"));
    layout->addWidget(label);
    m_placeholder = label;
    return container;
}

QWidget *PdfDocument::buildRealView(QWidget *parent) {
    if (!m_valid) {
        auto *label = new QLabel(QObject::tr("Could not open PDF:\n%1").arg(m_path), parent);
        label->setAlignment(Qt::AlignCenter);
        label->setTextInteractionFlags(Qt::TextSelectableByMouse);
        return label;
    }

    auto *view = new PageView(parent);
    view->setDocument(m_doc);
    view->setZoomMode(PageView::ZoomMode::Custom);
    view->setZoomFactor(1.0);
    // Fit-to-content on first show. Defer to the event loop so the
    // viewport has its real size after the tab insert + layout pass.
    // Re-checks zero size and bails. The small-doc upscale guard is the
    // spec: docs that already fit at 100% stay at 100% rather than blowing
    // up to fill the window.
    QTimer::singleShot(0, view, [this, view]() { applyInitialFitZoom(view); });
    m_view = view;
    applyViewMode();

    // Every overlay maps page points through the view, the one owner of page
    // geometry, so marks, text selection and form fields land where the page
    // is painted in every mode, zoom and DPI.
    auto docToView = [this](QPointF p, int page) -> QPointF {
        return m_view ? m_view->mapFromPage(page, p) : p;
    };
    auto viewToDoc = [this](QPointF p, int page) -> QPointF {
        return m_view ? m_view->mapToPage(page, p) : p;
    };
    auto pageAtView = [this](QPointF viewPt) -> int {
        if (!m_view)
            return -1;
        const int page = m_view->pageAt(viewPt);
        return page >= 0 ? page : m_view->currentPage();
    };

    auto *overlay = new AnnotationOverlay(view->viewport());
    overlay->setStore(&m_annotations);
    overlay->setPage(view->currentPage());
    overlay->setDocumentToView(docToView);
    overlay->setViewToDocument(viewToDoc);
    overlay->setPageAtViewPoint(pageAtView);
    overlay->setSourceSampler([this](QRectF docRect, QSize outPx, int page) -> QImage {
        if (!m_doc || page < 0 || docRect.isEmpty())
            return {};
        const QSizeF pagePts = pagePoints(page);
        if (pagePts.isEmpty())
            return {};
        const double sx = outPx.width() / docRect.width();
        const double sy = outPx.height() / docRect.height();
        const QSize fullPx(std::max(1, static_cast<int>(pagePts.width() * sx)),
                           std::max(1, static_cast<int>(pagePts.height() * sy)));
        return m_doc->render(page, fullPx,
                             QRect(static_cast<int>(docRect.x() * sx),
                                   static_cast<int>(docRect.y() * sy), outPx.width(),
                                   outPx.height()));
    });
    overlay->setTextSelectionProvider(
        [this](QPointF startDoc, QPointF endDoc, int page) -> std::vector<QRectF> {
            if (!m_doc || page < 0)
                return {};
            const PdfiumDocument::TextSpan sel = m_doc->selection(page, startDoc, endDoc);
            if (!sel.valid)
                return {};
            return sel.rects;
        });
    // Copy-able text for the same span, backing Select-tool Ctrl+C / Cmd+C
    // (Tool-precedence rule, AnnotationOverlay.h). PDFium's text extraction is
    // render-mode-agnostic — it reads the same Tj operators whether the glyphs
    // paint visibly or not, so this covers invisible-text-layer (scanned +
    // OCR'd) PDFs the same way it covers born-digital ones; see
    // pdfDocumentInvisibleRenderModeTextIsIngestedAndSelectable
    // (tests/test_adapters.cpp).
    overlay->setTextSelectionTextProvider(
        [this](QPointF startDoc, QPointF endDoc, int page) -> QString {
            if (!m_doc || page < 0)
                return {};
            return m_doc->selection(page, startDoc, endDoc).text;
        });
    // Point-over-text hover test for the Select-tool I-beam cursor (Tool-
    // precedence rule, case 2 — AnnotationOverlay.h). Reuses the per-page
    // line-level blocks ingestNativeTextLayer() feeds SelectableTextStore,
    // page-parameterised so it stays right for every visible page in
    // Continuous mode, not just the current one. ingestNativeTextLayer() is
    // idempotent (hasResults() short-circuits), so calling it on every hover
    // is a cheap no-op after the first for that page.
    overlay->setPointOverTextProvider([this](QPointF viewPt, int page) -> bool {
        if (!m_view || !m_doc || page < 0)
            return false;
        ingestNativeTextLayer(page);
        const QPointF pt = m_view->mapToPage(page, viewPt);
        for (const auto &b : m_selectableText.blocks(page)) {
            if (b.polygon.boundingRect().contains(pt.toPoint()) &&
                QPolygonF(b.polygon).containsPoint(pt, Qt::OddEvenFill))
                return true;
        }
        return false;
    });
    overlay->setGeometry(view->viewport()->rect());
    overlay->show();
    m_overlay = overlay;

    // Announce the page change to non-QObject IDocument consumers (Sidebar
    // page-sync, MainWindow auto-OCR / missing-model hint) through the
    // notifier, because IDocument is not a QObject. Fires on keyboard paging,
    // thumbnail jumps and scroll page crossings in every mode.
    QObject::connect(view, &PageView::currentPageChanged, &m_pageChangeNotifier,
                     &PageChangeNotifier::notifyPageChanged, Qt::UniqueConnection);
    QObject::connect(view, &PageView::currentPageChanged, overlay, [overlay](int page) {
        if (overlay)
            overlay->setPage(page);
    });
    QObject::connect(view, &PageView::geometryChanged, overlay,
                     QOverload<>::of(&QWidget::update));
    view->viewport()->installEventFilter(overlay);

    // --- Selectable-text layer ---
    // Sits beneath the annotation overlay so user-drawn shapes paint
    // on top of any highlighted selection. Initially empty (no OCR
    // results); MainWindow's auto-OCR pump or the Recognize Text
    // dialog populates the store and the layer wakes up.
    auto *textLayer = new SelectableTextLayer(view->viewport());
    textLayer->setStore(&m_selectableText);
    textLayer->setDocToView(docToView);
    textLayer->setPageAtView(pageAtView);
    // Feed the native text layer into the store for the initial page so
    // selection is live on born-digital docs immediately. Lazy, per page —
    // see ingestNativeTextLayer().
    ingestNativeTextLayer(view->currentPage());
    textLayer->setCurrentPage(view->currentPage());
    textLayer->setGeometry(view->viewport()->rect());
    textLayer->lower(); // sit below annotation overlay in the z-order
    textLayer->show();
    m_textLayer = textLayer;

    QObject::connect(view, &PageView::currentPageChanged, m_signalContext.get(),
                     [this](int page) {
                         // Ingest native text for the page the user just
                         // scrolled to before the layer refreshes its
                         // hit-test cache, so selection is ready on arrival.
                         ingestNativeTextLayer(page);
                         if (m_textLayer)
                             m_textLayer->setCurrentPage(page);
                     });
    QObject::connect(view, &PageView::geometryChanged, textLayer,
                     QOverload<>::of(&QWidget::update));

    // --- Form overlay ---
    auto *formOverlay = new FormOverlay(view->viewport());
    formOverlay->setDocumentToView(docToView);
    formOverlay->setPageSize([this](int page) -> QSizeF {
        if (!m_doc || page < 0)
            return {};
        return pagePoints(page);
    });
    // The form overlay is populated lazily: at createView time the qpdf
    // editor is usually not yet loaded (deferred), so this seeds fields only
    // if it happens to be live already. The real population happens on demand
    // in setFormFillingActive(), which forces the editor load — so the
    // initial empty overlay is expected and correct.
    if (m_editor && m_editor->isValid()) {
        formOverlay->setFields(m_editor->readFormFields());
    }
    formOverlay->setGeometry(view->viewport()->rect());
    formOverlay->hide(); // shown by MainWindow when form-filling is toggled on
    m_formOverlay = formOverlay;

    // Relayout form widgets on scroll / zoom / resize / mode switch.
    QObject::connect(view, &PageView::geometryChanged, formOverlay, &FormOverlay::relayout);
    // When the user edits a widget, write the value back to the editor.
    QObject::connect(formOverlay, &FormOverlay::fieldValueChanged, m_signalContext.get(),
                     [this](int id, const QString &value) { setFormFieldValue(id, value); });

    return view;
}

void PdfDocument::refreshViewPalette() {
    // The page view reads its surround colour from its own palette on every
    // paint (documentSurroundColor), so Qt's palette-change cascade keeps it
    // right with no pinned role to refresh.
    if (m_view)
        m_view->viewport()->update();
}

void PdfDocument::setAnnotationTool(AnnotationTool tool) {
    if (m_overlay)
        m_overlay->setActiveTool(tool);
}

void PdfDocument::setAnnotationStyle(const AnnotationStyle &style) {
    if (m_overlay)
        m_overlay->setStyle(style);
}

void PdfDocument::setPendingAnnotationText(const QString &text) {
    if (m_overlay)
        m_overlay->setPendingTextPreset(text);
}

void PdfDocument::setPendingSignaturePath(const QString &path) {
    if (m_overlay)
        m_overlay->setPendingSignaturePath(path);
}

void PdfDocument::applyViewMode() {
    if (!m_view)
        return;
    switch (m_viewMode) {
    case ViewMode::SinglePage:
        m_view->setPageMode(PageView::PageMode::SinglePage);
        break;
    case ViewMode::TwoPages:
        m_view->setPageMode(PageView::PageMode::TwoPages);
        break;
    case ViewMode::Continuous:
        m_view->setPageMode(PageView::PageMode::Continuous);
        break;
    }
    // A fit mode re-fits what is now on screen (a spread is wider than a
    // page); a literal zoom keeps its value, so 150 % means the same page
    // size in every mode. PageView does both on its own relayout.
}

void PdfDocument::setViewMode(ViewMode mode) {
    if (mode == m_viewMode)
        return; // nothing moved; re-navigating would be a redundant jump.
    // The page the user is on survives the switch: the model and the view
    // must never disagree about it afterwards.
    const int fromPage = currentPage();
    m_viewMode = mode;
    applyViewMode();
    goToPage(fromPage);
}

void PdfDocument::applyZoomFactor(double factor) {
    if (!m_view)
        return;
    const double clamped = std::clamp(factor, kZoomMin, kZoomMax);
    m_view->setZoomMode(PageView::ZoomMode::Custom);
    m_view->setZoomFactor(clamped);
}

void PdfDocument::zoomIn() {
    if (!m_view)
        return;
    applyZoomFactor(m_view->zoomFactor() * kZoomStep);
}

void PdfDocument::zoomOut() {
    if (!m_view)
        return;
    applyZoomFactor(m_view->zoomFactor() / kZoomStep);
}

void PdfDocument::zoomActual() {
    applyZoomFactor(1.0);
}

void PdfDocument::zoomFitWidth() {
    if (m_view)
        m_view->setZoomMode(PageView::ZoomMode::FitToWidth);
}

void PdfDocument::zoomFitPage() {
    if (m_view)
        m_view->setZoomMode(PageView::ZoomMode::FitInView);
}

QSize PdfDocument::contentSizeHint() const {
    // Used for the initial window sizing; force the deferred open to settle so
    // the page-0 size is available (the reads already ran on the worker).
    const_cast<PdfDocument *>(this)->ensureDocLoaded();
    if (!m_valid || !m_doc || m_doc->pageCount() <= 0)
        return {};
    const QSizeF pts = pagePoints(0);
    if (pts.isEmpty())
        return {};
    // At 100 % the view shows a point as logicalDpi / 72 logical pixels
    // (PageView::pixelsPerPoint), so the page's natural size follows it.
    const QScreen *screen = QGuiApplication::primaryScreen();
    const double dpiScale = screen ? screen->logicalDotsPerInchY() / 72.0 : 1.0;
    return QSize(static_cast<int>(std::ceil(pts.width() * dpiScale)),
                 static_cast<int>(std::ceil(pts.height() * dpiScale)));
}

void PdfDocument::applyInitialFitZoom(PageView *view) {
    if (!view || !m_doc || m_doc->pageCount() <= 0)
        return;
    if (m_initialZoomApplied)
        return;
    const QSizeF pagePts = pagePoints(0);
    if (pagePts.isEmpty())
        return;
    const QSize vp = view->viewport()->size();
    if (vp.width() <= 0 || vp.height() <= 0) {
        // Layout hasn't settled — retry on the next tick. The retry
        // chain stops as soon as the viewport reports a real size or
        // the view is destroyed.
        QTimer::singleShot(0, view, [this, view]() { applyInitialFitZoom(view); });
        return;
    }
    m_initialZoomApplied = true;
    // Doc already fits at 100% — leave it at actual size rather than
    // upscaling. Otherwise FitInView, so a later window resize re-fits
    // without the user having to press ⌘9 again.
    if (view->fitPageZoom() >= 1.0)
        return;
    view->setZoomMode(PageView::ZoomMode::FitInView);
}

void PdfDocument::triggerInitialZoomForTest() {
    if (m_view)
        applyInitialFitZoom(m_view);
}

ZoomMode PdfDocument::zoomMode() const {
    if (!m_view)
        return ZoomMode::Custom;
    switch (m_view->zoomMode()) {
    case PageView::ZoomMode::FitInView:
        return ZoomMode::FitInView;
    case PageView::ZoomMode::FitToWidth:
        return ZoomMode::FitToWidth;
    case PageView::ZoomMode::Custom:
        break;
    }
    // "Actual size" is a custom zoom of 1.0. We report it separately so the
    // persistence layer can preserve the user's intent (⌘0 vs an exact 100%
    // custom factor) — identical mechanically, different to the user.
    if (qFuzzyCompare(m_view->zoomFactor(), 1.0))
        return ZoomMode::Actual;
    return ZoomMode::Custom;
}

double PdfDocument::zoomFactor() const {
    return m_view ? m_view->zoomFactor() : 1.0;
}

void PdfDocument::applyZoomState(ZoomMode mode, double factor) {
    if (!m_view)
        return;
    // A (Custom, <=0.0) pair is the RecentEntry / DocumentTypeDefault "not
    // captured" sentinel (RecentEntry.h: "-1 / 0.0 sentinel values mean 'not
    // yet captured' -- the open path leaves the document at its natural
    // defaults in that case"), so it must apply nothing AND leave the
    // initial fit undecided. Bail before touching m_initialZoomApplied.
    // This mirrors ImageDocument::applyZoomState's identical guard and the
    // 2026-07-26 bug behind it — claiming the one-shot for a sentinel
    // strands the document at its raw constructor zoom forever. `!(factor >
    // 0.0)` rather than `factor <= 0.0` so a NaN factor also bails.
    if (mode == ZoomMode::Custom && !(factor > 0.0))
        return;
    // A restored (or user-chosen) zoom supersedes the first-open automatic
    // fit. buildRealView() schedules applyInitialFitZoom() on the event
    // loop, so without claiming the one-shot here that deferred fit fires
    // AFTER a restore and silently replaces the zoom the user actually left
    // the document at — and, because a fit-mode change re-lays-out the
    // document, it also throws away the restored scroll position.
    m_initialZoomApplied = true;
    switch (mode) {
    case ZoomMode::FitInView:
        m_view->setZoomMode(PageView::ZoomMode::FitInView);
        return;
    case ZoomMode::FitToWidth:
        m_view->setZoomMode(PageView::ZoomMode::FitToWidth);
        return;
    case ZoomMode::Actual:
        applyZoomFactor(1.0);
        return;
    case ZoomMode::Custom:
        if (factor > 0.0)
            applyZoomFactor(factor);
        return;
    }
}

int PdfDocument::scrollY() const {
    if (!m_view)
        return 0;
    return m_view->verticalScrollBar()->value();
}

void PdfDocument::applyScrollY(int y) {
    if (!m_view)
        return;
    auto *bar = m_view->verticalScrollBar();
    if (!bar)
        return;
    // Clamp to the bar's range — a saved scroll position from a doc
    // that has since been edited (pages removed, zoom changed) may
    // exceed the new maximum. Falling back to the closest valid
    // value is friendlier than landing at 0.
    const int clamped = std::clamp(y, bar->minimum(), bar->maximum());
    bar->setValue(clamped);
}

QImage PdfDocument::renderPageForOcr(int pageIndex) const {
    if (!m_valid || !m_doc || pageIndex < 0 || pageIndex >= m_doc->pageCount()) {
        return {};
    }
    // PP-OCRv3 caps the long side at 960 px internally, but we want a
    // little extra so smaller scans render legible glyphs. See
    // kOcrRenderDpi for the DPI rationale.
    const QSizeF pagePts = pagePoints(pageIndex);
    if (pagePts.isEmpty())
        return {};
    const int w = std::max(1, static_cast<int>(pagePts.width() / 72.0 * kOcrRenderDpi));
    const int h = std::max(1, static_cast<int>(pagePts.height() / 72.0 * kOcrRenderDpi));
    // The engine renders on opaque white paper, which is what the OCR
    // detector needs (it reads transparency as "outside the document").
    return m_doc->render(pageIndex, QSize(w, h));
}

QSizeF PdfDocument::pageSizeHint(int pageIndex) const {
    // Cheap page-geometry probe used by the sidebar to size each
    // thumbnail row by aspect. Mirrors the validity/bounds guards in
    // renderThumbnail but does no rendering: the sizes were read at open.
    if (!m_valid || !m_doc || pageIndex < 0 || pageIndex >= m_doc->pageCount()) {
        return {};
    }
    return pagePoints(pageIndex);
}

double PdfDocument::ocrSourceToDocScale(int pageIndex) const {
    if (!m_valid || !m_doc || pageIndex < 0 || pageIndex >= m_doc->pageCount())
        return 1.0;
    const QSizeF pagePts = pagePoints(pageIndex);
    if (pagePts.isEmpty())
        return 1.0;
    // renderPageForOcr rasterises at kOcrRenderDpi; recognized block
    // geometry therefore comes back in that pixel space, but docToView
    // (and native ingestion) work in PDF points. Derive the points-per-
    // pixel scale from the identical width computation so integer
    // truncation is accounted for exactly.
    const int renderedW = std::max(1, static_cast<int>(pagePts.width() / 72.0 * kOcrRenderDpi));
    return pagePts.width() / static_cast<double>(renderedW);
}

bool PdfDocument::pageHasText(int page) const {
    if (!m_valid || !m_doc || page < 0 || page >= m_doc->pageCount())
        return false;
    // Real per-page probe (not the coarse hasTextLayer() stub): a born-
    // digital page yields a non-empty extraction, an image-only scan
    // yields an empty string.
    return !m_doc->pageText(page).trimmed().isEmpty();
}

void PdfDocument::ingestNativeTextLayer(int page) {
    if (!m_valid || !m_doc || page < 0 || page >= m_doc->pageCount())
        return;
    // Never clobber real OCR output (or a prior native ingest) — the
    // store is the shared sink for both pipelines, and hasResults() is
    // the "already populated" guard.
    if (m_selectableText.hasResults(page))
        return;
    // Line-level TextBlocks: SelectableTextLayer selects whole blocks and
    // joins them with '\n', so line granularity matches its UX (a drag snaps
    // to lines, exactly like the OCR path's regions). One engine pass over
    // the page: its text split on CR/LF, each line with the hull of its
    // character rectangles, in points (what the layer's docToView expects).
    QString pageText;
    std::vector<OcrEngine::TextBlock> blocks;
    for (const PdfiumDocument::TextLine &line : m_doc->textLines(page)) {
        const QRectF &r = line.rect;
        OcrEngine::TextBlock b;
        b.text = line.text;
        b.polygon = QPolygon({QPoint(qRound(r.left()), qRound(r.top())),
                              QPoint(qRound(r.right()), qRound(r.top())),
                              QPoint(qRound(r.right()), qRound(r.bottom())),
                              QPoint(qRound(r.left()), qRound(r.bottom()))});
        // Native layer is exact, not a probabilistic OCR read.
        b.confidence = 1.0f;
        pageText += line.text;
        pageText += QLatin1Char('\n');
        blocks.push_back(std::move(b));
    }
    if (blocks.empty())
        return;
    // A stable non-zero content hash keyed off the page text, so the
    // store's 0 == "no entry" sentinel is never produced. The auto-OCR
    // scheduler skips text-layer docs anyway, so the exact value only
    // needs to be deterministic and non-zero.
    const std::uint64_t hash =
        static_cast<std::uint64_t>(qHash(pageText)) | 0x1ULL;
    m_selectableText.put(page, hash, std::move(blocks));
}

QImage PdfDocument::renderThumbnail(int pageIndex, QSize targetSize) {
    if (!m_valid || pageIndex < 0 || pageIndex >= m_doc->pageCount()) {
        return {};
    }
    const QSizeF pageSize = pagePoints(pageIndex);
    if (pageSize.isEmpty() || !targetSize.isValid() || targetSize.isEmpty()) {
        return {};
    }
    const double aspect = pageSize.width() / pageSize.height();
    int w = targetSize.width();
    int h = static_cast<int>(w / aspect);
    if (h > targetSize.height()) {
        h = targetSize.height();
        w = static_cast<int>(h * aspect);
    }
    // Opaque white paper: many PDFs paint no page background, and in dark
    // mode a transparent page would read as black text on dark grey.
    return m_doc->render(pageIndex, QSize(w, h));
}

int PdfDocument::currentPage() const {
    return m_view ? m_view->currentPage() : 0;
}

void PdfDocument::goToPage(int pageIndex) {
    if (!m_view || pageIndex < 0 || pageIndex >= pageCount())
        return;
    m_view->goToPage(pageIndex);
}

int PdfDocument::nextPageIndex() const {
    // In Two-Pages mode Next Page advances by a whole spread (the view knows
    // the spreads); Single and Continuous step one page.
    return m_view ? m_view->nextPageIndex() : currentPage() + 1;
}

int PdfDocument::previousPageIndex() const {
    return m_view ? m_view->previousPageIndex() : currentPage() - 1;
}

void PdfDocument::setSearchQuery(const QString &query) {
    if (!m_valid)
        return;
    m_searchQuery = query;
    m_currentResult = -1;
    m_seedPending = false;
    if (!query.isEmpty()) {
        // Where the reader is now: the first match at/after this page becomes
        // current once it streams in (onSearchHits).
        m_seedFromPage = currentPage();
        m_seedPending = true;
    }
    startSearch();
}

void PdfDocument::startSearch() {
    if (m_searchCancel)
        m_searchCancel->store(true);
    m_searchContext = std::make_unique<QObject>();
    m_searchHits.clear();
    refreshSearchHighlights();
    if (m_searchQuery.isEmpty() || !m_doc)
        return;
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    m_searchCancel = cancel;
    const std::shared_ptr<PdfiumDocument> doc = m_doc;
    const QString query = m_searchQuery;
    const QPointer<QObject> context(m_searchContext.get());
    // Off the GUI thread, page by page in order, posting each batch of
    // matches as it is found so the first hits show while the rest of a
    // long document is still being searched.
    (void)QtConcurrent::run([this, doc, query, cancel, context]() {
        std::vector<SearchHit> batch;
        const int n = doc->pageCount();
        auto post = [&]() {
            if (batch.empty() || cancel->load())
                return;
            QCoreApplication *app = QCoreApplication::instance();
            if (!app)
                return;
            QMetaObject::invokeMethod(
                app,
                [this, context, hits = std::move(batch)]() mutable {
                    // The context dies with the search (restart, clear,
                    // close), so a stale batch is dropped here.
                    if (context)
                        onSearchHits(std::move(hits));
                },
                Qt::QueuedConnection);
            batch.clear();
        };
        for (int p = 0; p < n && !cancel->load(); ++p) {
            // Background: the pages on screen and the GUI thread go first.
            for (auto &rects : doc->search(p, query, PdfiumDocument::Priority::Background))
                batch.push_back({p, std::move(rects)});
            if ((p + 1) % kSearchBatchPages == 0)
                post();
        }
        post();
    });
}

void PdfDocument::onSearchHits(std::vector<SearchHit> hits) {
    for (auto &h : hits)
        m_searchHits.push_back(std::move(h));
    if (m_seedPending) {
        // Re-seed against the larger result set: as hits stream in page
        // order, this converges on the first match at/after the reader's
        // page once that page is searched. User navigation (findNext /
        // findPrevious) clears m_seedPending and freezes their choice.
        const int seed = firstResultIndexAtOrAfter(m_seedFromPage);
        const bool settled = m_searchHits[static_cast<size_t>(seed)].page >= m_seedFromPage;
        if (seed != m_currentResult) {
            m_currentResult = seed;
            applySearchResultIndex(seed);
        }
        if (settled)
            m_seedPending = false;
    }
    refreshSearchHighlights();
}

int PdfDocument::firstResultIndexAtOrAfter(int page) const {
    const int total = static_cast<int>(m_searchHits.size());
    for (int i = 0; i < total; ++i) {
        if (m_searchHits[static_cast<size_t>(i)].page >= page)
            return i;
    }
    // Nothing at/after the page — wrap to the first match in the document.
    return 0;
}

void PdfDocument::ensureOutlineModel() const {
    if (m_outlineModel || !m_valid || !m_doc)
        return;
    m_outlineModel = std::make_unique<QStandardItemModel>();
    std::function<void(QStandardItem *, const std::vector<PdfiumDocument::OutlineNode> &)> add =
        [&](QStandardItem *parent, const std::vector<PdfiumDocument::OutlineNode> &nodes) {
            for (const auto &node : nodes) {
                auto *item = new QStandardItem(node.title);
                item->setEditable(false);
                item->setData(node.page, kOutlinePageRole);
                parent->appendRow(item);
                add(item, node.children);
            }
        };
    add(m_outlineModel->invisibleRootItem(), m_doc->outline());
}

QAbstractItemModel *PdfDocument::outlineModel() {
    ensureOutlineModel();
    return m_outlineModel.get();
}

bool PdfDocument::hasOutline() const {
    ensureOutlineModel();
    return m_outlineModel && m_outlineModel->rowCount() > 0;
}

void PdfDocument::goToOutlineEntry(const QModelIndex &index) {
    if (!m_valid || !m_view || !index.isValid())
        return;
    bool ok = false;
    const int page = index.data(kOutlinePageRole).toInt(&ok);
    if (!ok || page < 0 || page >= pageCount())
        return;
    goToPage(page);
}

void PdfDocument::refreshSearchHighlights() {
    if (!m_overlay)
        return;
    std::vector<AnnotationOverlay::SearchHighlight> highlights;
    for (size_t i = 0; i < m_searchHits.size(); ++i) {
        const bool isCurrent = static_cast<int>(i) == m_currentResult;
        for (const QRectF &r : m_searchHits[i].rects)
            highlights.push_back({m_searchHits[i].page, r, isCurrent});
    }
    m_overlay->setSearchHighlights(std::move(highlights));
}

void PdfDocument::applySearchResultIndex(int index) {
    if (!m_view || index < 0 || index >= static_cast<int>(m_searchHits.size()))
        return;
    const SearchHit &hit = m_searchHits[static_cast<size_t>(index)];
    QRectF bounds;
    for (const QRectF &r : hit.rects)
        bounds |= r;
    m_view->ensureVisible(hit.page, bounds);
}

void PdfDocument::findNext() {
    const int count = static_cast<int>(m_searchHits.size());
    if (!m_view || count <= 0)
        return;
    m_seedPending = false;
    m_currentResult = (m_currentResult + 1) % count;
    applySearchResultIndex(m_currentResult);
    refreshSearchHighlights();
}

void PdfDocument::findPrevious() {
    const int count = static_cast<int>(m_searchHits.size());
    if (!m_view || count <= 0)
        return;
    m_seedPending = false;
    m_currentResult = (m_currentResult - 1 + count) % count;
    applySearchResultIndex(m_currentResult);
    refreshSearchHighlights();
}

void PdfDocument::clearSearch() {
    m_searchQuery.clear();
    m_currentResult = -1;
    m_seedPending = false;
    startSearch();
}

int PdfDocument::searchMatchCount() const {
    return static_cast<int>(m_searchHits.size());
}

int PdfDocument::currentSearchMatchIndex() const {
    if (m_currentResult < 0 || m_currentResult >= static_cast<int>(m_searchHits.size()))
        return -1;
    // 1-based for display; the convention every "X of Y" UI uses.
    return m_currentResult + 1;
}

std::vector<int> PdfDocument::pagesWithSearchMatches() const {
    std::vector<int> out;
    for (const SearchHit &h : m_searchHits) {
        if (out.empty() || out.back() != h.page)
            out.push_back(h.page);
    }
    return out;
}

void PdfDocument::print(QWidget *dialogParent) {
    if (!m_valid) {
        return;
    }

    QPrinter printer(QPrinter::HighResolution);
    printer.setDocName(displayName());
    printer.setFromTo(1, m_doc->pageCount());
    QPrintDialog dialog(&printer, dialogParent);
    if (dialog.exec() != QDialog::Accepted) {
        return;
    }

    const int first = printer.fromPage() > 0 ? printer.fromPage() - 1 : 0;
    const int last = printer.toPage() > 0 ? printer.toPage() - 1 : m_doc->pageCount() - 1;
    if (first > last) {
        return;
    }

    QPainter painter;
    if (!painter.begin(&printer)) {
        return;
    }

    const QRect target = printer.pageLayout().paintRectPixels(printer.resolution());
    for (int page = first; page <= last; ++page) {
        const QSizeF pagePts = pagePoints(page);
        if (pagePts.isEmpty())
            continue;

        const double aspect = pagePts.width() / pagePts.height();
        int w = target.width();
        int h = static_cast<int>(w / aspect);
        if (h > target.height()) {
            h = target.height();
            w = static_cast<int>(h * aspect);
        }
        const QImage img = m_doc->render(page, QSize(w, h));
        const int x = target.x() + (target.width() - w) / 2;
        const int y = target.y() + (target.height() - h) / 2;
        painter.drawImage(QPoint(x, y), img);

        if (page < last) {
            printer.newPage();
        }
    }
    painter.end();
}

bool PdfDocument::reloadViewerFromEditor() {
    // Any edit-driven reload derefs m_doc; make sure the deferred open has been
    // adopted first (idempotent — a no-op once loaded).
    ensureDocLoaded();
    if (!m_editor || !m_editor->isValid()) {
        return false;
    }
    // A page-graph mutation may add or remove AcroForm fields, so the
    // cached form-detection result is now stale.
    m_hasFormFieldsCache.reset();
    auto preview =
        std::make_unique<ScopedTempFile>(QStringLiteral("trailer-preview-XXXXXX.pdf"));
    if (!preview->isValid()) {
        return false;
    }
    const QString previewPath = preview->path();
    if (!m_editor->save(previewPath)) {
        return false;
    }

    const int savedPage = currentPage();
    std::shared_ptr<PdfiumDocument> doc = PdfiumDocument::open(previewPath, m_password, nullptr);
    if (!doc)
        return false;
    adoptEngineDocument(std::move(doc));
    m_previewFile = std::move(preview);
    if (m_view && savedPage >= 0 && savedPage < pageCount())
        m_view->goToPage(savedPage);
    // Any reload is the result of a page-level mutation (rotate,
    // delete, move, crop, insert). The OCR cache is keyed on the raw
    // page raster — clear it wholesale rather than try to be clever
    // about which pages survived. The auto-OCR pump will re-enqueue
    // work for the visible page after the reload settles.
    m_selectableText.clear();
    return true;
}

void PdfDocument::rotatePage(int pageIndex, int degreesClockwise) {
    ensureEditorLoaded();
    if (!m_valid || !m_editor || !m_editor->isValid()) {
        return;
    }
    if (pageIndex < 0 || pageIndex >= pageCount()) {
        return;
    }
    auto cmd = std::make_unique<RotatePageCommand>(pageIndex, degreesClockwise);
    if (!cmd->apply(*m_editor))
        return;
    m_pdfUndoStack.push_back(std::move(cmd));
    recordPdfCommandApplied();
    if (reloadViewerFromEditor()) {
        m_dirty = true;
    }
}

bool PdfDocument::canUndo() const { return !m_undoLog.empty(); }

bool PdfDocument::canRedo() const { return !m_redoLog.empty(); }

bool PdfDocument::undo() {
    // Pop the single chronological log so the most recent op is undone
    // first, regardless of which stack it came from.
    if (m_undoLog.empty())
        return false;
    const UndoSource src = m_undoLog.back();
    if (src == UndoSource::Annotation) {
        if (!m_annotations.canUndo()) {
            // Should be unreachable: historyEvicted keeps the log's
            // annotation count in lockstep with the store. Degrade to
            // a warning + no-op rather than claim an undo happened;
            // drop the orphaned entry so older (valid) log entries
            // stay reachable.
            qWarning("PdfDocument::undo: log expects an annotation frame but the "
                     "AnnotationStore history is empty; dropping the orphaned entry");
            m_undoLog.pop_back();
            return false;
        }
        m_undoLog.pop_back();
        m_annotations.undo();
    } else {
        if (m_pdfUndoStack.empty()) {
            // Runtime guard, not an assert: a log/stack desync here
            // would otherwise call .back() on an empty vector — UB in
            // release builds where Q_ASSERT compiles out. Warn, drop
            // the orphaned entry, and refuse.
            qWarning("PdfDocument::undo: log expects a PdfCommand but the command "
                     "stack is empty; dropping the orphaned entry");
            m_undoLog.pop_back();
            return false;
        }
        m_undoLog.pop_back();
        auto cmd = std::move(m_pdfUndoStack.back());
        m_pdfUndoStack.pop_back();
        cmd->revert(*m_editor);
        m_pdfRedoStack.push_back(std::move(cmd));
        reloadViewerFromEditor();
        m_dirty = true;
    }
    m_redoLog.push_back(src);
    return true;
}

bool PdfDocument::redo() {
    // Inverse of undo(): pop the redo log and re-apply on the stack the
    // entry came from, in the order the ops were originally undone.
    if (m_redoLog.empty())
        return false;
    const UndoSource src = m_redoLog.back();
    if (src == UndoSource::Annotation) {
        if (!m_annotations.canRedo()) {
            qWarning("PdfDocument::redo: log expects an annotation frame but the "
                     "AnnotationStore redo history is empty; dropping the orphaned entry");
            m_redoLog.pop_back();
            return false;
        }
        m_redoLog.pop_back();
        m_annotations.redo();
    } else {
        if (m_pdfRedoStack.empty()) {
            qWarning("PdfDocument::redo: log expects a PdfCommand but the command "
                     "stack is empty; dropping the orphaned entry");
            m_redoLog.pop_back();
            return false;
        }
        m_redoLog.pop_back();
        auto cmd = std::move(m_pdfRedoStack.back());
        m_pdfRedoStack.pop_back();
        cmd->apply(*m_editor);
        m_pdfUndoStack.push_back(std::move(cmd));
        reloadViewerFromEditor();
        m_dirty = true;
    }
    m_undoLog.push_back(src);
    return true;
}

void PdfDocument::recordPdfCommandApplied() {
    // A new qpdf-level edit invalidates all redo — the two redo stacks
    // and the unified redo log — then appends to the chronological undo
    // log.
    m_pdfRedoStack.clear();
    m_annotations.clearRedo();
    m_redoLog.clear();
    m_undoLog.push_back(UndoSource::PdfCommand);
}

void PdfDocument::deletePages(const std::vector<int> &pageIndices) {
    ensureEditorLoaded();
    if (!m_valid || !m_editor || !m_editor->isValid() || pageIndices.empty()) {
        return;
    }
    const int before = m_editor->pageCount();
    if (static_cast<int>(pageIndices.size()) >= before) {
        return; // refuse to delete every page
    }
    auto cmd = std::make_unique<DeletePagesCommand>(pageIndices);
    if (!cmd->apply(*m_editor))
        return;
    m_pdfUndoStack.push_back(std::move(cmd));
    recordPdfCommandApplied();
    if (reloadViewerFromEditor()) {
        m_dirty = true;
    }
}

bool PdfDocument::extractPages(const std::vector<int> &pageIndices, const QString &destPath) const {
    ensureEditorLoaded();
    if (!m_valid || !m_editor || !m_editor->isValid())
        return false;
    return m_editor->extractPages(pageIndices, destPath);
}

bool PdfDocument::cropPage(int pageIndex, double leftPts, double topPts, double rightPts,
                           double bottomPts) {
    ensureEditorLoaded();
    if (!m_valid || !m_editor || !m_editor->isValid())
        return false;
    auto cmd = std::make_unique<CropPageCommand>(std::vector<int>{pageIndex}, leftPts, topPts,
                                                 rightPts, bottomPts);
    if (!cmd->apply(*m_editor))
        return false;
    m_pdfUndoStack.push_back(std::move(cmd));
    recordPdfCommandApplied();
    if (reloadViewerFromEditor()) {
        m_dirty = true;
        return true;
    }
    return false;
}

bool PdfDocument::cropPages(const std::vector<int> &pageIndices, double leftPts, double topPts,
                            double rightPts, double bottomPts) {
    ensureEditorLoaded();
    if (!m_valid || !m_editor || !m_editor->isValid() || pageIndices.empty()) {
        return false;
    }
    // A single user gesture cropping N pages produces ONE command so
    // Ctrl-Z reverts the whole batch atomically (CropPageCommand
    // captures each affected page's original /CropBox internally).
    auto cmd = std::make_unique<CropPageCommand>(pageIndices, leftPts, topPts, rightPts, bottomPts);
    if (!cmd->apply(*m_editor))
        return false;
    m_pdfUndoStack.push_back(std::move(cmd));
    recordPdfCommandApplied();
    if (reloadViewerFromEditor()) {
        m_dirty = true;
        return true;
    }
    return false;
}

bool PdfDocument::insertPagesFrom(const QString &sourcePath, int insertAtIndex) {
    ensureEditorLoaded();
    if (!m_valid || !m_editor || !m_editor->isValid()) {
        return false;
    }
    auto cmd = std::make_unique<InsertPagesCommand>(sourcePath, insertAtIndex);
    if (!cmd->apply(*m_editor)) {
        // apply() returns false on any failure (bad source, no pages,
        // qpdf throw). Don't push a failed command — mirrors the
        // rotatePage pattern.
        return false;
    }
    m_pdfUndoStack.push_back(std::move(cmd));
    recordPdfCommandApplied();
    if (reloadViewerFromEditor()) {
        m_dirty = true;
        return true;
    }
    return false;
}

void PdfDocument::movePage(int from, int to) {
    ensureEditorLoaded();
    if (!m_valid || !m_editor || !m_editor->isValid()) {
        return;
    }
    const int total = m_editor->pageCount();
    if (from < 0 || from >= total || to < 0 || to >= total || from == to) {
        return;
    }
    auto cmd = std::make_unique<MovePageCommand>(from, to);
    if (!cmd->apply(*m_editor))
        return;
    m_pdfUndoStack.push_back(std::move(cmd));
    recordPdfCommandApplied();
    if (reloadViewerFromEditor()) {
        m_dirty = true;
    }
}

bool PdfDocument::save(const QString &newPath) {
    // Synchronous entry point (tests + save-model where blocking is fine): adopt
    // the deferred open on THIS (GUI/calling) thread so m_valid is definitive
    // before the qpdf begin-phase guards on it. The async two-phase save
    // (saveBeginQpdfPhase on a worker) deliberately does NOT call ensureDocLoaded
    // — it must not touch m_doc/widgets off the GUI thread — and relies on the
    // invariant that a document is always adopted (viewed) before an async save.
    ensureDocLoaded();
    auto ctx = saveBeginQpdfPhase(newPath);
    if (!ctx)
        return false;
    return saveCommitOnUi(*ctx);
}

bool PdfDocument::hasPendingDestructiveAnnotation() {
    // See the header comment: force the complete annotation set to be present
    // (the deferred sweep may still be in flight) before scanning, so this
    // safety gate can never MISS a disk-resident redaction/signature and let it
    // be silently burned in by a keep snapshot.
    ensureAnnotationsLoadedSync();
    for (const Annotation &a : m_annotations.annotations()) {
        if (a.type == AnnotationType::Redaction || a.type == AnnotationType::Signature)
            return true;
    }
    return false;
}

bool PdfDocument::writeRecoverySnapshot(const QString &sidecarPath) {
    // Auto-save calls this instead of save(): it must NEVER write the backing
    // file and must NOT clear the dirty flag. We snapshot the CURRENT editor
    // graph (structural page edits included) to a throwaway temp, reload it
    // into a scratch editor, and bake the in-memory annotations into THAT —
    // never our live m_editor, since writeAnnotations() appends and
    // applyRedactions()/flattenSignatures() are destructive. The live document
    // (m_editor / m_path / m_doc / dirty flags) is left completely untouched;
    // only the sidecar is written.
    if (m_forceRecoverySnapshotFailureForTesting)
        return false; // test seam: exercise the ⌥⌘Q snapshot-preflight fallback
    ensureDocLoaded(); // definitive m_valid before the guards below
    ensureEditorLoaded();
    ensureAnnotationsLoadedSync();
    if (!m_valid || !m_editor || !m_editor->isValid() || sidecarPath.isEmpty())
        return false;

    const QString scratch = makeUniqueTempPath(QStringLiteral("trailer-recovery-XXXXXX.pdf"));
    if (scratch.isEmpty())
        return false;
    struct ScratchGuard {
        QString path;
        ~ScratchGuard() {
            if (!path.isEmpty())
                QFile::remove(path);
        }
    } guard{scratch};

    // m_editor->save() serializes the live editor graph via QPDFWriter::write()
    // — a read of the QPDF, not a structural mutation — so the live editor is
    // left intact and usable; all destructive annotation baking happens on the
    // separate `snap` editor below. (This relies on save() not reordering /
    // rewriting the live graph in place; if that ever changes, snapshot from a
    // reloaded copy instead.)
    if (!m_editor->save(scratch))
        return false;
    PdfEditor snap;
    if (!snap.load(scratch) || !snap.isValid())
        return false;

    const std::vector<Annotation> anns = m_annotations.annotations();
    // Strip any managed markup annotations the scratch carried over from the
    // current graph (forms/links/popups are preserved), so the in-memory
    // store is the single source of truth and nothing is duplicated.
    if (!snap.clearManagedAnnotations())
        return false;
    if (!snap.applyRedactions(anns))
        return false;
    if (!snap.flattenSignatures(anns))
        return false;
    if (!snap.writeAnnotations(anns))
        return false;
    return snap.save(sidecarPath);
}

bool PdfDocument::recoverFrom(const QString &sidecarPath) {
    if (sidecarPath.isEmpty() || !QFileInfo::exists(sidecarPath))
        return false;
    ensureDocLoaded(); // definitive m_valid + non-null m_doc before use
    ensureEditorLoaded();
    if (!m_valid || !m_doc)
        return false;

    // If the deferred annotation sweep is already in flight, drain and discard
    // it: we are about to replace the annotation store wholesale from the
    // recovery snapshot, and the sweep reads the BACKING file — letting it
    // commit afterwards would append the backing file's annotations on top of
    // the recovered set. (At the normal open-time call site the sweep has not
    // been kicked yet; this is a defensive drain.)
    if (m_backgroundLoadStarted && m_backgroundWatcher) {
        m_backgroundWatcher->future().waitForFinished();
        m_backgroundWatcher.reset();
    }

    // Keep pointing Save at the user's real file; load content from the
    // sidecar. The backing file is not touched here.
    const QString backing = m_path;

    // Load the live editor/viewer from a PRIVATE copy of the sidecar, never the
    // sidecar path itself. The sidecar path is deterministic for this backing
    // file, so it is exactly what the next auto-save tick overwrites — if the
    // live m_editor/m_doc held that path open, the tick would truncate the file
    // out from under them (blocker: corrupt recovered doc / unsaveable work).
    // The private copy is owned for the document's lifetime.
    auto recoveryCopy =
        std::make_unique<ScopedTempFile>(QStringLiteral("trailer-recovered-XXXXXX.pdf"));
    if (!recoveryCopy->isValid())
        return false;
    // Manual truncating byte-copy rather than QFile::copy: makeUniqueTempPath
    // reserves-then-removes the destination, but on Windows a QTemporaryFile's
    // handle can outlive close() so the reserved file may still exist when we
    // get here — QFile::copy refuses to overwrite an existing destination and
    // fails. Opening the destination WriteOnly|Truncate overwrites regardless,
    // on every platform, and touches no non-Qt writer / rename / delete-of-open
    // path.
    {
        QFile src(sidecarPath);
        QFile dst(recoveryCopy->path());
        if (!src.open(QIODevice::ReadOnly) ||
            !dst.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return false;
        constexpr qint64 kChunk = 1 << 20; // 1 MiB
        while (!src.atEnd()) {
            const QByteArray chunk = src.read(kChunk);
            if (chunk.isEmpty())
                break;
            if (dst.write(chunk) != chunk.size())
                return false;
        }
        dst.close();
        src.close();
    }
    const QString content = recoveryCopy->path();

    // Stage both engines on the recovered bytes before touching the live
    // ones, so a bad snapshot leaves the document as it was.
    std::shared_ptr<PdfiumDocument> recovered = PdfiumDocument::open(content, m_password, nullptr);
    if (!recovered)
        return false;
    auto recoveredEditor = std::make_shared<PdfEditor>();
    if (!recoveredEditor->load(content) || !recoveredEditor->isValid())
        return false;
    m_editor = recoveredEditor;
    adoptEngineDocument(std::move(recovered));
    m_recoveryBackingFile = std::move(recoveryCopy);
    m_editorLoaded = true;
    m_path = backing;
    m_hasFormFieldsCache.reset();

    // Repopulate annotations from the recovered content so they are live,
    // editable objects again. Mirror the save-reload churn guard so this is
    // not logged as a user edit.
    m_suppressUndoLog = true;
    m_annotations.clear();
    for (Annotation &a : m_editor->readAnnotations()) {
        m_annotations.add(std::move(a));
    }
    m_annotations.clearHistory();
    m_suppressUndoLog = false;

    // The store is now the single source of truth for markup annotations.
    // Strip the managed markup annotations from the editor graph (forms/links
    // survive) so a later explicit Save — which appends the store's set to the
    // editor's /Annots — does not DUPLICATE the recovered annotations. Without
    // this, recover + Save writes each recovered stroke twice.
    m_editor->clearManagedAnnotations();

    // The store is fully populated from the recovery snapshot: mark the
    // deferred annotation load DONE so the view-attach background sweep
    // (startBackgroundLoad, kicked from annotations()) short-circuits instead
    // of reading the backing file and appending its annotations over the
    // recovered set. This is the blocker guard — without it a previously-
    // annotated backing PDF would have its saved annotations duplicated on
    // recovery.
    m_annotationsLoaded = true;
    m_backgroundLoadStarted = true;

    // The recovered edits are unsaved: mark dirty so they are visible and the
    // close/Save flow treats them as pending. The source stays byte-identical
    // until the user explicitly Saves.
    m_annotationsModified = true;
    m_dirty = true;
    return true;
}

std::optional<PdfDocument::SaveContext> PdfDocument::saveBeginQpdfPhase(const QString &newPath) {
    // Saving flushes pending annotations into the qpdf graph, so both the
    // editor and the (possibly deferred) annotation store must be live.
    ensureEditorLoaded();
    ensureAnnotationsLoadedSync();
    if (!m_valid || !m_editor || !m_editor->isValid()) {
        return std::nullopt;
    }
    const QString targetPath = newPath.isEmpty() ? m_path : newPath;
    if (targetPath.isEmpty()) {
        return std::nullopt;
    }

    // Save-time conflict guard: refuse to overwrite the baselined original if
    // it changed under us and this isn't a deliberate "Keep mine" clobber.
    // Runs before any bytes are written so no on-disk data is touched; the
    // caller surfaces the conflict banner.
    // Capture the force state BEFORE the guard consumes it so the commit
    // phase can honour a deliberate clobber during its own re-stat (F1).
    const bool forced = m_forceSaveOverExternalChange;
    if (saveWouldClobberExternalChange(targetPath)) {
        return std::nullopt;
    }

    // Order matters: apply redactions first so their rasterised page
    // image replaces the old content stream before anything else runs.
    // Then flatten signatures so they survive as page content when the
    // file is re-read (readAnnotations does not reconstruct image
    // stamps). Finally, write every other annotation as /Annot.
    if (!m_editor->applyRedactions(m_annotations.annotations())) {
        return std::nullopt;
    }
    if (!m_editor->flattenSignatures(m_annotations.annotations())) {
        return std::nullopt;
    }
    if (!m_editor->writeAnnotations(m_annotations.annotations())) {
        return std::nullopt;
    }

    SaveContext ctx;
    ctx.targetPath = targetPath;
    ctx.forced = forced;
    ctx.sameFile = !m_path.isEmpty() && QFileInfo(targetPath).canonicalFilePath() ==
                                            QFileInfo(m_path).canonicalFilePath();

    if (ctx.sameFile) {
        // Stage to a temp file so a partial write doesn't clobber the
        // original. The UI-phase rename is atomic. makeUniqueTempPath
        // (not QTemporaryFile) so qpdf can open the path for writing
        // on Windows — see util/TempPath.h for the rationale.
        ctx.writePath = makeUniqueTempPath(QStringLiteral("trailer-save-XXXXXX.pdf"));
        if (ctx.writePath.isEmpty()) {
            return std::nullopt;
        }
        if (!m_editor->save(ctx.writePath)) {
            QFile::remove(ctx.writePath);
            return std::nullopt;
        }
    } else {
        ctx.writePath = targetPath;
        if (!m_editor->save(ctx.writePath)) {
            return std::nullopt;
        }
    }
    return ctx;
}

bool PdfDocument::saveCommitOnUi(const SaveContext &ctx) {
    // The commit half reloads m_doc from the written bytes; make sure the
    // initial open has been adopted first (idempotent once loaded).
    ensureDocLoaded();
    if (ctx.sameFile) {
        // Commit-time re-stat guard (F1). The begin phase's guard ran on a
        // worker thread and the destructive remove+rename below can land
        // several seconds later; an external writer may have replaced the
        // file in that window. Re-stat against the baseline right before we
        // touch the on-disk file. If an uncaused external change is now
        // present and this isn't a deliberate "Keep mine" clobber, abort
        // WITHOUT removing/renaming — the original on-disk bytes survive and
        // the staged temp is dropped. The caller re-checks externalChangeState
        // and routes this to the conflict banner (F6). The baseline is left
        // untouched so that re-check still sees the conflict.
        if (!ctx.forced) {
            const ExternalChangeState st = externalChangeState();
            if (st == ExternalChangeState::CleanExternalChange ||
                st == ExternalChangeState::DirtyConflict) {
                QFile::remove(ctx.writePath);
                return false;
            }
        }
        // Close the engine's handle so we can rename over the file on
        // Windows (Linux/macOS don't strictly need this but it matches
        // behaviour). The view keeps its laid-out pages and paints them as
        // paper until the reopened document below replaces this one.
        m_doc->close();
        // Same story for the qpdf editor: QPDF::processFile leaves
        // m_path open for lazy stream reads, and Windows refuses
        // DeleteFile on a handle opened without FILE_SHARE_DELETE.
        // We rebuild a fresh editor from the post-rename file at the
        // end of this method, so dropping the old one now costs
        // nothing. (Linux/macOS would tolerate the open handle; this
        // is purely a Windows shield.)
        m_editor.reset();
        auto restoreOnFailure = [this]() {
            m_editor = std::make_shared<PdfEditor>();
            m_editor->load(m_path);
            if (auto doc = PdfiumDocument::open(m_path, m_password, nullptr))
                adoptEngineDocument(std::move(doc));
        };
        if (QFile::exists(ctx.targetPath) && !QFile::remove(ctx.targetPath)) {
            // Restore the original handle and bail; the staged temp
            // is leaked on disk but the user's file is untouched.
            restoreOnFailure();
            return false;
        }
        if (!QFile::rename(ctx.writePath, ctx.targetPath)) {
            restoreOnFailure();
            return false;
        }
    }

    m_path = ctx.targetPath;
    m_editor = std::make_shared<PdfEditor>();
    m_editor->load(m_path);
    // The editor is freshly loaded from the saved bytes; keep the lazy
    // gate consistent and drop the stale form-detection cache.
    m_editorLoaded = true;
    m_hasFormFieldsCache.reset();

    const int savedPage = currentPage();
    std::shared_ptr<PdfiumDocument> saved = PdfiumDocument::open(m_path, m_password, nullptr);
    if (!saved)
        return false;
    adoptEngineDocument(std::move(saved));
    m_previewFile.reset();
    // A successful Save repoints m_editor/m_doc at the backing file above, so a
    // private recovery-backing copy (if this doc was restored from a sidecar)
    // is no longer referenced — release it.
    m_recoveryBackingFile.reset();
    if (m_view && savedPage >= 0 && savedPage < pageCount())
        m_view->goToPage(savedPage);
    m_dirty = false;
    // Reload annotations from the saved editor without disturbing the
    // unified undo log — this churn is not user edits.
    m_suppressUndoLog = true;
    m_annotations.clear();
    for (Annotation &a : m_editor->readAnnotations()) {
        m_annotations.add(std::move(a));
    }
    m_annotations.clearHistory();
    m_suppressUndoLog = false;
    m_annotationsModified = false;
    // Annotation history was just cleared; the qpdf page-command stacks
    // are retained, so rebuild the unified log to match them.
    m_undoLog.assign(m_pdfUndoStack.size(), UndoSource::PdfCommand);
    m_redoLog.assign(m_pdfRedoStack.size(), UndoSource::PdfCommand);
    // Refresh the external-change baseline to the bytes we just wrote so our
    // own save never trips the conflict guard / monitor.
    captureFileBaseline();
    return true;
}

bool PdfDocument::reloadFromDisk() {
    if (m_path.isEmpty() || !QFileInfo::exists(m_path))
        return false;
    // Compose with the file watcher (#89): a reload arriving while the initial
    // off-thread open is still in flight must SUPERSEDE it, not race it. Drain
    // and adopt the in-flight open first, then the synchronous reload below
    // replaces m_doc/m_editor with the fresh on-disk bytes. The retarget then
    // fires against the final, swapped-in view.
    ensureDocLoaded();
    ensureEditorLoaded();

    const int savedPage = currentPage();

    // Rebuild the qpdf editor and the engine document from the on-disk bytes,
    // mirroring saveCommitOnUi's reload half. A clean-doc reload discards our
    // (empty) edit state; the banner's explicit Reload discards edits the user
    // chose to drop, so there is nothing to preserve either way.
    //
    // Stage the new editor BEFORE disturbing the live one so a failed qpdf
    // parse leaves the current document fully intact (nothing swapped, nothing
    // closed).
    auto newEditor = std::make_shared<PdfEditor>();
    if (!newEditor->load(m_path)) {
        // The current editor + engine document are untouched; the view still
        // shows the previous content.
        return false;
    }

    // The editor parsed. Now open the engine on the same bytes; if that
    // fails, keep the existing editor and document (don't swap in the staged
    // one) so the view isn't left blank — the F9 partial-failure gap.
    std::shared_ptr<PdfiumDocument> fresh = PdfiumDocument::open(m_path, m_password, nullptr);
    if (!fresh)
        return false;
    adoptEngineDocument(std::move(fresh));
    m_editor = newEditor;
    m_editorLoaded = true;
    m_hasFormFieldsCache.reset();
    m_previewFile.reset();
    m_valid = true;
    if (m_view && savedPage >= 0 && savedPage < pageCount())
        m_view->goToPage(savedPage);

    // Drop every edit stack — a reload replaces the document wholesale.
    m_pdfUndoStack.clear();
    m_pdfRedoStack.clear();
    m_undoLog.clear();
    m_redoLog.clear();
    m_suppressUndoLog = true;
    m_annotations.clear();
    for (Annotation &a : m_editor->readAnnotations())
        m_annotations.add(std::move(a));
    m_annotations.clearHistory();
    m_suppressUndoLog = false;
    m_annotationsModified = false;
    m_dirty = false;

    captureFileBaseline();
    return true;
}

std::vector<FormField> PdfDocument::formFields() const {
    const_cast<PdfDocument *>(this)->ensureDocLoaded(); // definitive m_valid
    ensureEditorLoaded();
    if (!m_valid || !m_editor || !m_editor->isValid())
        return {};
    return m_editor->readFormFields();
}

bool PdfDocument::setFormFieldValue(int id, const QString &value) {
    ensureEditorLoaded();
    if (!m_valid || !m_editor || !m_editor->isValid())
        return false;
    const bool ok = m_editor->setFormFieldValue(id, value);
    if (ok)
        m_dirty = true;
    return ok;
}

void PdfDocument::setFormFillingActive(bool active) {
    if (active) {
        // Turning form-filling on is a genuine editor need.
        ensureEditorLoaded();
    }
    if (m_formOverlay) {
        if (active) {
            // Refresh fields in case the document changed since
            // the overlay was last populated.
            if (m_editor && m_editor->isValid()) {
                m_formOverlay->setFields(m_editor->readFormFields());
            }
            m_formOverlay->setGeometry(m_view ? m_view->viewport()->rect() : QRect{});
            m_formOverlay->show();
        } else {
            m_formOverlay->hide();
        }
    }
}

bool PdfDocument::exportWithPassword(const QString &destPath, const QString &password) {
    ensureDocLoaded(); // definitive m_valid before the guards below
    ensureEditorLoaded();
    ensureAnnotationsLoadedSync();
    if (!m_valid || !m_editor || !m_editor->isValid())
        return false;
    if (destPath.isEmpty())
        return false;
    // Write annotations into the editor's QPDF graph (same as save),
    // then serialize to `destPath` with AES-256 encryption. We write to
    // a separate destination only — never overwrite the source file —
    // so the in-memory state remains unencrypted and further edits keep
    // working normally.
    if (!m_editor->applyRedactions(m_annotations.annotations()))
        return false;
    if (!m_editor->flattenSignatures(m_annotations.annotations()))
        return false;
    if (!m_editor->writeAnnotations(m_annotations.annotations()))
        return false;
    EncryptionOptions enc;
    enc.userPassword = password;
    return m_editor->save(destPath, enc);
}

bool PdfDocument::reduceFileSize(const QString &destPath) {
    ensureDocLoaded(); // definitive m_valid before the guards below
    ensureEditorLoaded();
    ensureAnnotationsLoadedSync();
    if (!m_valid || !m_editor || !m_editor->isValid())
        return false;
    if (destPath.isEmpty())
        return false;
    // Flush pending annotations first so the reduced output reflects
    // everything the user sees on screen. Linearization + object-
    // stream regeneration then re-packs the document.
    if (!m_editor->applyRedactions(m_annotations.annotations()))
        return false;
    if (!m_editor->flattenSignatures(m_annotations.annotations()))
        return false;
    if (!m_editor->writeAnnotations(m_annotations.annotations()))
        return false;
    return m_editor->saveReduced(destPath);
}

QStringList PdfAdapter::mimeTypes() const {
    return {QStringLiteral("application/pdf")};
}

QStringList PdfAdapter::extensions() const {
    return {QStringLiteral("pdf")};
}

namespace {

// Default prompt. Pops a modal QInputDialog on the active window with
// the password echo hidden. Returns nullopt if the user cancels or if
// there's no window to parent to (e.g. offscreen UAT without an
// installed test shim — we refuse to spin a dialog into the void).
std::optional<QString> defaultPasswordPrompt(const QString &path, int attempt) {
    QWidget *parent = QApplication::activeWindow();
    if (!parent)
        return std::nullopt;
    const int maxAttempts = 3;
    const QString title =
        attempt == 0
            ? QObject::tr("Password required")
            : QObject::tr("Password required (%1 attempts left)").arg(maxAttempts - attempt);
    const QString prompt = QObject::tr("“%1” is password-protected. Enter the password to open it.")
                               .arg(QFileInfo(path).fileName());
    bool ok = false;
    const QString pw =
        QInputDialog::getText(parent, title, prompt, QLineEdit::Password, QString(), &ok);
    if (!ok)
        return std::nullopt;
    return pw;
}

PdfAdapter::PasswordPrompt &activePasswordPrompt() {
    static PdfAdapter::PasswordPrompt prompt = defaultPasswordPrompt;
    return prompt;
}

} // namespace

void PdfAdapter::setPasswordPrompt(PasswordPrompt prompt) {
    activePasswordPrompt() = prompt ? std::move(prompt) : defaultPasswordPrompt;
}

PdfAdapter::PasswordPrompt PdfAdapter::passwordPrompt() {
    return activePasswordPrompt();
}

std::unique_ptr<IDocument> PdfAdapter::open(const QString &path) {
    auto doc = std::make_unique<PdfDocument>(path);

    // Password-gated PDF: prompt up to three times. Each iteration
    // asks the currently-installed PasswordPrompt hook; a nullopt
    // response ends the loop and leaves the document in its locked
    // state (createView falls back to a "Could not open" label).
    const int maxAttempts = 3;
    auto &prompt = activePasswordPrompt();
    for (int attempt = 0; attempt < maxAttempts && doc->needsPassword(); ++attempt) {
        std::optional<QString> pw = prompt(path, attempt);
        if (!pw)
            break;
        doc->unlock(*pw);
    }
    return doc;
}

} // namespace trailer
