#pragma once

#include "shared/config.hpp"
#include "shared/ocr_result.hpp"
#include "shared/translate_engine.hpp"
#include "ui/live_text_layout.hpp"
#include <QComboBox>
#include <QElapsedTimer>
#include <QFrame>
#include <QImage>
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QTextEdit>
#include <QVariantAnimation>
#include <QWidget>
#include <atomic>
#include <optional>
#include <thread>
#include <vector>

namespace hyprcapture::ui {

// A display/input layer only. The annotation canvas and its history stay owned
// by AnnotationEditor; recognition never sees its composited annotation output.
class LiveTextLayer final : public QWidget {
    Q_OBJECT
  public:
    explicit LiveTextLayer(QWidget* canvas);
    ~LiveTextLayer() override;
    void configure(const OcrConfig& config, NotificationBackend backend, bool allowed);
    void configureTranslate(const TranslateConfig& config);
    void setSource(const QImage& base);
    void setView(const QTransform& transform);
    void setReservedRect(const QRect& rect);
    void toggle();
    void activateSelection();
    void activateTranslate();
    void turnOff(bool instant = false);
    void stop();
    bool isOn() const { return m_on; }
    bool busy() const { return m_busy; }
    bool available() const { return m_allowed && m_config.mode != "off"; }
    bool translateAvailable() const { return m_allowed && m_translateConfig.mode != "off"; }
    bool copyOnly() const;
    bool supportsCopyAll() const;
    bool fallback() const;
    QString tooltip() const;
    void selectAll();
    void clearSelection();
    bool hasSelection() const { return !selectedText().isEmpty(); }
    void copySelection(bool all = false);
    void copyAllText();
    void translateSelection();
    void translateImage();
    void setTranslatedView(bool translated);
    bool isTranslatedView() const { return m_translatedView && !m_translatedPlates.empty(); }
    bool isTranslateCardVisible() const;
    bool isModeBarExpanded() const { return m_modeBarExpanded; }
    void setModeBarExpanded(bool expanded);
    void closeTranslateCard();
    void copyAllTranslation();
    QImage translatedOverlayImage() const;
    QString selectedText() const;
    const LiveTextLayout& textLayout() const { return activeLayout(); }

  signals:
    void stateChanged();
    void iconShake(qreal offset);
    void recognized();
    void translationReady();
    void feedback(const QString& message, bool error);

  protected:
    bool event(QEvent* event) override;
    bool eventFilter(QObject* object, QEvent* event) override;
    void changeEvent(QEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void paintEvent(QPaintEvent*) override;
    void mousePressEvent(QMouseEvent*) override;
    void mouseMoveEvent(QMouseEvent*) override;
    void mouseReleaseEvent(QMouseEvent*) override;
    void mouseDoubleClickEvent(QMouseEvent*) override;
    void wheelEvent(QWheelEvent*) override;
    void keyPressEvent(QKeyEvent*) override;
    void keyReleaseEvent(QKeyEvent*) override;
    void contextMenuEvent(QContextMenuEvent*) override;

  private:
    enum class Phase { Idle, Scan, Reveal, Fade, CopyFlash };
    struct TranslatedPlate {
        QRectF rect;
        QColor bgColor;
        QColor borderColor;
        QColor fgColor;
        QColor textShadowColor;
        QString translatedText;
        QFont font;
        Qt::Alignment alignment = Qt::AlignLeft;
        bool frostedPill = false;
        bool darkBackdrop = true;
        double angleDeg = 0.0;
        QPointF pivot;
        QImage blurredBackdrop;
        std::vector<QString> wrappedLines;
        std::vector<QRectF> lineRects;
    };
    struct ImageTranslateCacheEntry {
        qint64 imageKey = 0;
        std::string sourceLang;
        std::string targetLang;
        std::string enginePref;
        std::string detectedSource;
        std::string resolvedTarget;
        std::string engineUsed;
        std::vector<QString> blockTranslations;
    };

    const LiveTextLayout& activeLayout() const;
    void startJob();
    void cancelJob();
    void cancelTranslateJobs(bool includeInstall = false);
    void receive(quint64 generation, OcrResponse response);
    void startSelectionTranslation(const QString& text);
    void receiveSelectionTranslation(quint64 generation, TranslateResponse response);
    void startImageTranslation();
    void receiveImageTranslation(quint64 generation, std::string sourceReq, std::string targetReq, std::string engineReq, TranslateResponse response);
    void toggleTranslateEngine();
    bool prefersCloudTranslate() const;
    QString translatingStatusText() const;
    void startModelInstall();
    void finishModelInstall(bool ok, const QString& error);
    void buildTranslatedPlates(const std::vector<QString>& blockTranslations);
    void paintTranslatedPlates(QPainter& painter, const QTransform& transform, qreal opacity) const;
    void finishScan();
    void reveal();
    void animate(QVariantAnimation& animation, int duration, QEasingCurve::Type easing,
                 std::function<void(qreal)> frame, std::function<void()> finished = {});
    void toast(const QString& text);
    void fail(const QString& error);
    void shake();
    void repaintImage();
    void updateSelectionBar();
    void updateModeBar();
    void positionTranslateCard();
    void styleFloatingControls();
    void populateLanguageCombos();
    void refreshAutoLanguageLabels();
    void syncTargetCombos();
    void updateTranslateCardUi();
    void retranslateControls();
    QString languageDisplayName(const std::string& code) const;
    QString engineBadgeText(const std::string& engineUsed) const;
    int runIndexAt(QPointF imagePoint) const;
    QRect imageRect() const;
    QRect statusPillRect(const QString& text) const;
    QRect toastRect() const;
    void forward(QEvent* event);
    bool reducedMotion() const;

    OcrConfig m_config;
    TranslateConfig m_translateConfig;
    NotificationBackend m_backend = NotificationBackend::System;
    bool m_allowed = false, m_on = false, m_busy = false, m_cached = false;
    bool m_pendingReveal = false, m_copyAllPending = false, m_forceInteractive = false;
    bool m_autoTranslatePending = false, m_translatedView = false;
    bool m_translateBusy = false, m_imageTranslateBusy = false;
    bool m_translateModelMissing = false, m_installBusy = false, m_retryImageAfterInstall = false;
    bool m_selecting = false, m_dragPending = false, m_panning = false, m_space = false;
    bool m_fallbackWarned = false;
    qint64 m_sourceCacheKey = 0;
    QImage m_base;
    QTransform m_transform;
    LiveTextLayout m_layout;
    LiveTextLayout m_translatedLayout;
    OcrResponse m_results;
    std::vector<TranslatedPlate> m_translatedPlates;
    std::vector<ImageTranslateCacheEntry> m_imageTranslateCache;

    std::string m_translateSourceLang = "auto";
    std::string m_translateTargetLang = "auto";
    std::string m_cloudEnginePref = "auto";
    std::string m_lastDetectedSource;
    std::string m_lastResolvedTarget;
    std::string m_lastEngineUsed;
    QString m_translateInputText;
    QString m_translateOutputText;
    QString m_translateError;
    QRectF m_translateAnchorRect;

    std::jthread m_worker;
    std::jthread m_translateWorker;
    std::jthread m_imageTranslateWorker;
    std::jthread m_installWorker;
    std::atomic_bool m_translateCancel{false};
    std::atomic_bool m_imageTranslateCancel{false};
    std::atomic_bool m_installCancel{false};
    quint64 m_generation = 0;
    quint64 m_translateGen = 0;
    quint64 m_imageTranslateGen = 0;

    int m_anchor = -1, m_caret = -1, m_hoveredRun = -1;
    QElapsedTimer m_clickClock;
    QPointF m_clickPosition, m_dragStartPos;
    Phase m_phase = Phase::Idle;
    qreal m_dim = 0, m_opacity = 1, m_scan = 0, m_reveal = 1, m_copyPulse = 0;
    QString m_toast;
    qreal m_toastOpacity = 0, m_toastSlide = 0;

    QFrame* m_selectionBar = nullptr;
    QPushButton* m_copyBtn = nullptr;
    QPushButton* m_translateBtn = nullptr;
    QPushButton* m_copyAllBtn = nullptr;

    QFrame* m_modeBar = nullptr;
    QWidget* m_modeControls = nullptr;
    QPushButton* m_modeToggleBtn = nullptr;
    QPushButton* m_modeOriginalBtn = nullptr;
    QPushButton* m_modeTranslatedBtn = nullptr;
    QComboBox* m_modeTargetCombo = nullptr;
    QPushButton* m_modeEngineBtn = nullptr;
    QPushButton* m_modeCopyAllTranslationBtn = nullptr;
    QRect m_reservedRect;
    bool m_modeBarExpanded = false;

    QFrame* m_translateCard = nullptr;
    QComboBox* m_translateSourceCombo = nullptr;
    QPushButton* m_translateSwapBtn = nullptr;
    QComboBox* m_translateTargetCombo = nullptr;
    QLabel* m_translateBadge = nullptr;
    QPushButton* m_translateCloseBtn = nullptr;
    QLabel* m_translateStatusLabel = nullptr;
    QTextEdit* m_translateOutput = nullptr;
    QWidget* m_installPanel = nullptr;
    QLabel* m_installPromptLabel = nullptr;
    QProgressBar* m_installProgress = nullptr;
    QLabel* m_installDetailLabel = nullptr;
    QPushButton* m_downloadModelBtn = nullptr;
    QPushButton* m_cancelDownloadBtn = nullptr;
    QPushButton* m_copyTranslationBtn = nullptr;
    QPushButton* m_translateImageFromCardBtn = nullptr;

    QVariantAnimation m_dimAnimation, m_scanAnimation, m_phaseAnimation, m_copyAnimation, m_toastAnimation, m_shakeAnimation;
};
} // namespace hyprcapture::ui
