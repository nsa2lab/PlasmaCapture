#include "plasma/config_store.hpp"
#include "plasma/ipc.hpp"
#include "shared/config.hpp"
#include "shared/ocr_engine.hpp"
#include "shared/ocr_result.hpp"
#include "shared/ocr_scene.hpp"
#include "shared/translate_engine.hpp"
#include "ui/annotation_editor.hpp"
#include "ui/capture_output.hpp"
#include "ui/capture_overlay.hpp"
#include "ui/clipboard_utils.hpp"
#include "ui/i18n.hpp"
#include "ui/live_text_layer.hpp"
#include "ui/live_text_layout.hpp"
#include "ui/pinned_image.hpp"
#include "ui/result_thumbnail.hpp"
#include "ui/scroll_capture.hpp"
#include "ui/scroll_stitcher.hpp"
#include "ui/watermark.hpp"

#include <KSystemClipboard>
#include <LayerShellQt/Shell>
#include <LayerShellQt/Window>

#include <QAbstractButton>
#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QFont>
#include <QFrame>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QMimeData>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPushButton>
#include <QScreen>
#include <QTextCursor>
#include <QTextEdit>
#include <QTimer>
#include <QToolButton>
#include <QWheelEvent>
#include <QWidget>
#include <QWindow>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

void die(const std::string& msg) {
    std::cerr << "[FAIL] " << msg << std::endl;
    std::exit(1);
}

void require(bool cond, const std::string& msg) {
    if (!cond) die(msg);
}

void processFor(int ms) {
    QElapsedTimer t;
    t.start();
    while (t.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        usleep(10000);
    }
}

QImage makeOcrTestImage() {
    QImage img(1160, 480, QImage::Format_RGBA8888);
    img.fill(Qt::white);
    QPainter p(&img);
    p.setRenderHint(QPainter::TextAntialiasing, true);
    QFont font(QStringLiteral("DejaVu Sans"), 32);
    font.setBold(false);
    p.setFont(font);
    p.setPen(Qt::black);
    p.drawText(QRect(48, 36, 1064, 90), Qt::AlignLeft | Qt::AlignVCenter,
               QString::fromUtf8("PlasmaCapture Ekran Okuma Testi"));
    p.drawText(QRect(48, 140, 1064, 90), Qt::AlignLeft | Qt::AlignVCenter,
               QString::fromUtf8("İstanbul Şehir Öğrenci Çiçek Üzüm ğüşöçı"));
    p.drawText(QRect(48, 244, 1064, 90), Qt::AlignLeft | Qt::AlignVCenter,
               QString::fromUtf8("DAĞLIK ÖĞLE ŞUBAT ÜLKE ÇAĞRI İŞLEM"));
    p.drawText(QRect(48, 348, 1064, 90), Qt::AlignLeft | Qt::AlignVCenter,
               QString::fromUtf8("Hello World 2026"));
    p.end();
    return img;
}

QImage makeTranslateTestImage() {
    QImage img(1160, 660, QImage::Format_RGBA8888);
    img.fill(QColor(244, 247, 252, 255));
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    // Top dark app chrome + hero header (tests dark-surface plate matching!)
    p.fillRect(QRect(0, 0, 1160, 48), QColor(20, 25, 34));
    p.fillRect(QRect(0, 48, 1160, 134), QColor(29, 36, 49));
    p.setPen(QPen(QColor(54, 66, 86), 1));
    p.drawLine(0, 182, 1160, 182);

    QFont heroTitle(QStringLiteral("DejaVu Sans"), 26, QFont::Bold);
    p.setFont(heroTitle);
    p.setPen(QColor(244, 248, 255));
    p.drawText(QRect(52, 62, 1056, 48), Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("PlasmaCapture Offline Translation"));

    QFont heroSub(QStringLiteral("DejaVu Sans"), 17, QFont::Normal);
    p.setFont(heroSub);
    p.setPen(QColor(198, 212, 232));
    p.drawText(QRect(52, 116, 1056, 44), Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("Private local neural translation runs completely offline on your computer."));

    // Two side-by-side light cards (tests multi-column blocks + light-surface plate matching!)
    auto drawLightCard = [&](const QRect& r, const QString& heading, const QStringList& lines) {
        p.setPen(QPen(QColor(210, 220, 234), 1.5));
        p.setBrush(QColor(255, 255, 255));
        p.drawRoundedRect(r, 14, 14);
        QFont hf(QStringLiteral("DejaVu Sans"), 19, QFont::Bold);
        p.setFont(hf);
        p.setPen(QColor(22, 29, 41));
        p.drawText(QRect(r.left() + 26, r.top() + 22, r.width() - 52, 38), Qt::AlignLeft | Qt::AlignVCenter, heading);
        QFont bf(QStringLiteral("DejaVu Sans"), 15, QFont::Normal);
        p.setFont(bf);
        p.setPen(QColor(45, 55, 72));
        int y = r.top() + 74;
        for (const QString& ln : lines) {
            p.drawText(QRect(r.left() + 26, y, r.width() - 52, 36), Qt::AlignLeft | Qt::AlignVCenter, ln);
            y += 38;
        }
    };

    drawLightCard(QRect(40, 206, 480, 224),
                  QStringLiteral("Instant Text Selection"),
                  {
                      QStringLiteral("Select words on your capture"),
                      QStringLiteral("to translate them offline"),
                      QStringLiteral("without using cloud servers."),
                  });

    drawLightCard(QRect(640, 206, 480, 224),
                  QStringLiteral("Keyboard Shortcuts"),
                  {
                      QStringLiteral("Press T to translate text."),
                      QStringLiteral("Press Shift+T to translate"),
                      QStringLiteral("the whole image at once."),
                  });

    // Bottom dark security callout card (tests dark-surface plate matching in lower region!)
    const QRect secCard(40, 456, 1080, 164);
    p.setPen(QPen(QColor(62, 82, 110), 1.5));
    p.setBrush(QColor(28, 37, 52));
    p.drawRoundedRect(secCard, 14, 14);
    QFont secTitle(QStringLiteral("DejaVu Sans"), 18, QFont::Bold);
    p.setFont(secTitle);
    p.setPen(QColor(225, 244, 255));
    p.drawText(QRect(secCard.left() + 26, secCard.top() + 20, secCard.width() - 52, 36),
               Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("Security Verification"));
    QFont secBody(QStringLiteral("DejaVu Sans"), 15, QFont::Normal);
    p.setFont(secBody);
    p.setPen(QColor(232, 240, 250));
    p.drawText(QRect(secCard.left() + 26, secCard.top() + 68, secCard.width() - 52, 36),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("Every model file is verified with SHA-256 before loading."));
    p.drawText(QRect(secCard.left() + 26, secCard.top() + 108, secCard.width() - 52, 36),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("Zero network connections are opened during translation."));

    p.end();
    return img;
}

QImage makeTopEdgeTextImage() {
    // Tight capture where text starts right at y=6 (zero blank top margin!)
    QImage img(760, 260, QImage::Format_RGBA8888);
    img.fill(QColor(255, 255, 255, 255));
    QPainter p(&img);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    p.fillRect(QRect(0, 0, 760, 56), QColor(26, 33, 46));
    p.setFont(QFont(QStringLiteral("DejaVu Sans"), 22, QFont::Bold));
    p.setPen(QColor(246, 250, 255));
    p.drawText(QRect(20, 6, 720, 44), Qt::AlignCenter,
               QStringLiteral("Offline translation never hides text."));

    p.setFont(QFont(QStringLiteral("DejaVu Sans"), 17, QFont::Normal));
    p.setPen(QColor(24, 30, 42));
    p.drawText(QRect(28, 72, 704, 38), Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("Controls stay outside your captured region"));
    p.drawText(QRect(28, 114, 704, 38), Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("so every translated line remains readable."));

    p.fillRect(QRect(20, 174, 720, 66), QColor(240, 245, 252));
    p.setPen(QColor(30, 44, 68));
    p.drawText(QRect(36, 186, 688, 42), Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("Drag the grip handle to move the bar freely."));

    p.end();
    return img;
}

QImage makeFullscreenTopTextImage(const QSize& size = QSize(1280, 760)) {
    const int w = std::max(1000, size.width());
    const int h = std::max(640, size.height());
    // Edge-to-edge fullscreen capture with translated header right at top-center (y=12..68)!
    QImage img(w, h, QImage::Format_RGBA8888);
    img.fill(QColor(246, 248, 252, 255));
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    // Top-center dark banner right at y=0..86 where the old mode bar used to overlap!
    p.fillRect(QRect(0, 0, w, 86), QColor(22, 28, 39));
    p.setFont(QFont(QStringLiteral("DejaVu Sans"), 24, QFont::Bold));
    p.setPen(QColor(245, 249, 255));
    p.drawText(QRect(80, 12, w - 160, 56), Qt::AlignCenter,
               QStringLiteral("Top-Center Headline Must Stay Unobstructed"));

    // Main document body
    p.setPen(QPen(QColor(210, 219, 232), 1.5));
    p.setBrush(Qt::white);
    p.drawRoundedRect(QRect(80, 120, w - 160, std::min(460, h - 260)), 14, 14);
    p.setFont(QFont(QStringLiteral("DejaVu Sans"), 20, QFont::Bold));
    p.setPen(QColor(20, 28, 40));
    p.drawText(QRect(120, 150, w - 240, 42), Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("Fullscreen Translation Placement"));
    p.setFont(QFont(QStringLiteral("DejaVu Sans"), 17, QFont::Normal));
    p.setPen(QColor(42, 52, 68));
    p.drawText(QRect(120, 212, w - 240, 40), Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("When a capture fills the entire monitor, the translation bar"));
    p.drawText(QRect(120, 258, w - 240, 40), Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("automatically docks away from headings and body text."));
    p.drawText(QRect(120, 336, w - 240, 40), Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("All toolbar buttons and translated words stay completely clear."));

    p.end();
    return img;
}

QImage makeBusyPhotoEnglishImage() {
    // Rich high-variance photograph (sunset sky gradient, sun, layered mountain ridges,
    // pine silhouettes, rippling water reflections) with outlined/shadowed & -6.5 deg tilted text!
    const int w = 1160, h = 680;
    QImage img(w, h, QImage::Format_RGBA8888);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    // 1. Vibrant sunset sky gradient
    QLinearGradient sky(0, 0, 0, h * 0.62);
    sky.setColorAt(0.0, QColor(28, 36, 92));
    sky.setColorAt(0.35, QColor(122, 54, 128));
    sky.setColorAt(0.72, QColor(232, 108, 72));
    sky.setColorAt(1.0, QColor(255, 198, 96));
    p.fillRect(QRect(0, 0, w, static_cast<int>(h * 0.62)), sky);

    // Glowing sun + warm clouds
    QRadialGradient sun(w * 0.68, h * 0.34, 150);
    sun.setColorAt(0.0, QColor(255, 250, 210, 255));
    sun.setColorAt(0.4, QColor(255, 195, 95, 200));
    sun.setColorAt(1.0, QColor(255, 120, 60, 0));
    p.setPen(Qt::NoPen);
    p.setBrush(sun);
    p.drawEllipse(QPointF(w * 0.68, h * 0.34), 150, 150);

    // Textured cloud streaks
    for (int i = 0; i < 18; ++i) {
        const int cx = (i * 197 + 40) % (w + 120) - 60;
        const int cy = 26 + (i * 43) % 210;
        const int cw = 110 + (i * 37) % 160;
        const int ch = 16 + (i * 13) % 26;
        p.setBrush(QColor(255, 210 - (i % 4) * 20, 180 - (i % 3) * 25, 78));
        p.drawRoundedRect(QRect(cx, cy, cw, ch), ch / 2, ch / 2);
    }

    // 2. Layered mountain ridges (creates high contrast diagonal edges right behind text!)
    QPolygonF m1;
    m1 << QPointF(0, 420) << QPointF(140, 220) << QPointF(290, 310) << QPointF(470, 175)
       << QPointF(650, 285) << QPointF(830, 195) << QPointF(1010, 290) << QPointF(w, 230)
       << QPointF(w, 430) << QPointF(0, 430);
    p.setBrush(QColor(68, 46, 98, 240));
    p.drawPolygon(m1);

    QPolygonF m2;
    m2 << QPointF(0, 440) << QPointF(110, 310) << QPointF(260, 365) << QPointF(420, 275)
       << QPointF(590, 355) << QPointF(760, 260) << QPointF(940, 345) << QPointF(1080, 285)
       << QPointF(w, 340) << QPointF(w, 450) << QPointF(0, 450);
    p.setBrush(QColor(38, 34, 68, 250));
    p.drawPolygon(m2);

    // 3. Lake water with colorful ripples + pine foliage silhouettes
    QLinearGradient lake(0, 430, 0, h);
    lake.setColorAt(0.0, QColor(145, 76, 92));
    lake.setColorAt(0.45, QColor(42, 68, 96));
    lake.setColorAt(1.0, QColor(18, 42, 54));
    p.fillRect(QRect(0, 430, w, h - 430), lake);

    for (int y = 440; y < h; y += 9) {
        const int shift = (y * 17) % 140;
        p.setBrush(QColor(255, 192, 120, 62));
        p.drawRect(QRect((shift * 5) % (w - 160), y, 120 + (y % 70), 3));
        p.setBrush(QColor(22, 92, 108, 85));
        p.drawRect(QRect((shift * 9 + 180) % (w - 200), y + 4, 150 + (y % 50), 3));
    }

    // Foreground jagged pines along bottom & sides
    p.setBrush(QColor(14, 34, 28, 235));
    for (int x = 10; x < w; x += 38) {
        const int th = 55 + ((x * 29) % 85);
        QPolygonF tree;
        tree << QPointF(x, h) << QPointF(x + 19, h - th) << QPointF(x + 38, h);
        p.drawPolygon(tree);
    }

    auto drawOutlinedText = [&](const QPointF& pos, const QFont& font, const QString& text,
                                const QColor& fill, const QColor& outline, qreal strokeW, qreal angleDeg = 0.0) {
        p.save();
        p.translate(pos);
        if (!qFuzzyIsNull(angleDeg))
            p.rotate(angleDeg);
        QPainterPath path;
        const QFontMetricsF fm(font);
        const double tw = fm.horizontalAdvance(text);
        path.addText(-tw * 0.5, fm.ascent() * 0.4, font, text);
        // Drop shadow
        p.save();
        p.translate(3.0, 4.0);
        p.fillPath(path, QColor(0, 0, 0, 150));
        p.restore();
        // Thick crisp outline + bright fill
        p.strokePath(path, QPen(outline, strokeW, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.fillPath(path, fill);
        p.restore();
    };

    // 1. Top white outlined headline over sunset sky/clouds
    drawOutlinedText(QPointF(w * 0.5, 96.0),
                     QFont(QStringLiteral("DejaVu Sans"), 34, QFont::Bold),
                     QStringLiteral("EXPLORE THE WILD MOUNTAINS"),
                     QColor(255, 255, 255), QColor(18, 16, 32), 6.0, 0.0);

    // 2. Middle tilted (-6.5 deg) golden-yellow outlined banner over mountain ridges
    drawOutlinedText(QPointF(w * 0.5, 326.0),
                     QFont(QStringLiteral("DejaVu Sans"), 30, QFont::Bold),
                     QStringLiteral("SPECIAL SUMMER GUIDE 2026"),
                     QColor(255, 234, 88), QColor(24, 16, 10), 6.0, -6.5);

    // 3. Bottom white shadowed caption over busy lake ripples & pine silhouettes
    drawOutlinedText(QPointF(w * 0.5, 556.0),
                     QFont(QStringLiteral("DejaVu Sans"), 24, QFont::Bold),
                     QStringLiteral("Text written on photos stays clear."),
                     QColor(248, 252, 255), QColor(10, 22, 32), 5.0, 0.0);

    p.end();
    return img;
}

QImage makeBusyPhotoTurkishImage() {
    const int w = 1100, h = 500;
    QImage img(w, h, QImage::Format_RGBA8888);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    QLinearGradient bg(0, 0, w, h);
    bg.setColorAt(0.0, QColor(18, 86, 114));
    bg.setColorAt(0.5, QColor(168, 72, 106));
    bg.setColorAt(1.0, QColor(224, 152, 62));
    p.fillRect(img.rect(), bg);

    p.setPen(Qt::NoPen);
    for (int i = 0; i < 24; ++i) {
        const int bx = (i * 157 + 30) % w;
        const int by = (i * 97 + 20) % h;
        const int br = 24 + (i * 19) % 58;
        p.setBrush(QColor(255, 240, 210, 42));
        p.drawEllipse(QPointF(bx, by), br, br);
    }

    auto drawPosterLine = [&](int cy, int ptSize, const QString& text, const QColor& fill) {
        QFont font(QStringLiteral("DejaVu Sans"), ptSize, QFont::Bold);
        QPainterPath path;
        const QFontMetricsF fm(font);
        const double tw = fm.horizontalAdvance(text);
        path.addText((w - tw) * 0.5, cy + fm.ascent() * 0.35, font, text);
        p.strokePath(path, QPen(QColor(16, 18, 28), 5.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        p.fillPath(path, fill);
    };

    drawPosterLine(105, 30, QString::fromUtf8("İstanbul Güneşli Öğle Manzarası"), QColor(255, 255, 255));
    drawPosterLine(250, 28, QString::fromUtf8("Şehir Çiçekleri ve Dağlık Ülke"), QColor(255, 236, 110));
    drawPosterLine(390, 24, QString::fromUtf8("ÇAĞRI İŞLEM ŞUBAT ğüşöçı 2026"), QColor(242, 252, 255));

    p.end();
    return img;
}

QImage makeColorfulGraphic(int w, int h) {
    QImage img(w, h, QImage::Format_RGBA8888);
    img.fill(QColor(24, 34, 52, 255));
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(46, 178, 255, 255));
    p.drawRoundedRect(20, 20, w - 40, h - 40, 16, 16);
    p.setBrush(QColor(255, 198, 60, 255));
    p.drawEllipse(w / 2 - 40, h / 2 - 40, 80, 80);
    p.end();
    return img;
}

QImage makeWatermarkPng() {
    QImage img(160, 64, QImage::Format_RGBA8888);
    img.fill(Qt::transparent);
    QPainter p(&img);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setBrush(QColor(220, 40, 40, 210));
    p.setPen(Qt::NoPen);
    p.drawRoundedRect(4, 4, 152, 56, 10, 10);
    p.setPen(Qt::white);
    p.setFont(QFont(QStringLiteral("DejaVu Sans"), 18, QFont::Bold));
    p.drawText(img.rect(), Qt::AlignCenter, QStringLiteral("WM QA"));
    p.end();
    return img;
}

int countDiffPixels(const QImage& a, const QImage& b) {
    QImage ia = a.convertToFormat(QImage::Format_RGBA8888);
    QImage ib = b.convertToFormat(QImage::Format_RGBA8888);
    if (ia.size() != ib.size()) return -1;
    int diffs = 0;
    for (int y = 0; y < ia.height(); ++y) {
        const auto* pa = ia.constScanLine(y);
        const auto* pb = ib.constScanLine(y);
        for (int x = 0; x < ia.width(); ++x) {
            if (std::memcmp(pa + x * 4, pb + x * 4, 4) != 0)
                ++diffs;
        }
    }
    return diffs;
}

int cmdMakeAssets(const QString& dir) {
    QDir().mkpath(dir);
    const QImage ocr = makeOcrTestImage().convertToFormat(QImage::Format_RGBA8888);
    require(ocr.save(dir + "/ocr_tr_en.png", "PNG"), "save ocr_tr_en.png");
    {
        QFile raw(dir + "/ocr_tr_en.rgba");
        require(raw.open(QIODevice::WriteOnly | QIODevice::Truncate), "open ocr_tr_en.rgba");
        for (int y = 0; y < ocr.height(); ++y)
            raw.write(reinterpret_cast<const char*>(ocr.constScanLine(y)), ocr.width() * 4);
        raw.close();
    }
    require(makeColorfulGraphic(320, 200).save(dir + "/pin_test.png", "PNG"), "save pin_test.png");
    require(makeColorfulGraphic(320, 200).save(dir + "/pin_test.jpg", "JPG", 92), "save pin_test.jpg");
    require(makeWatermarkPng().save(dir + "/watermark.png", "PNG"), "save watermark.png");
    const QImage trImg = makeTranslateTestImage().convertToFormat(QImage::Format_RGBA8888);
    require(trImg.save(dir + "/translate_ui_en.png", "PNG"), "save translate_ui_en.png");
    {
        QFile raw(dir + "/translate_ui_en.rgba");
        require(raw.open(QIODevice::WriteOnly | QIODevice::Truncate), "open translate_ui_en.rgba");
        for (int y = 0; y < trImg.height(); ++y)
            raw.write(reinterpret_cast<const char*>(trImg.constScanLine(y)), trImg.width() * 4);
        raw.close();
    }
    std::cout << "[PASS] Generated QA assets in " << dir.toStdString() << std::endl;
    return 0;
}

int cmdUnit(int argc, char** argv, const QString& tmpDir) {
    qputenv("QT_WAYLAND_SHELL_INTEGRATION", "layer-shell");
    qputenv("HYPRCAPTURE_REDUCED_MOTION", "1");
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("plasmacapture-qa"));
    app.setQuitOnLastWindowClosed(false);

    // 1. Config auto-detection & upgrade tests
    {
        const auto detected = hyprcapture::plasma::detectOcrDefaults();
        require(detected.available, "detectOcrDefaults().available must be true");
        require(detected.mode == "both", "detectOcrDefaults().mode must be 'both', got: " + detected.mode);
        require(detected.engine == "auto" || detected.engine == "tesseract",
                "detectOcrDefaults().engine unexpected: " + detected.engine);
        require(detected.sceneModelInstalled && detected.resolvedEngine == "scene",
                "expected installed PP-OCRv5 scene engine to resolve to 'scene', got: " + detected.resolvedEngine);
        require(detected.languages.find("tur") != std::string::npos && detected.languages.find("eng") != std::string::npos,
                "detectOcrDefaults().languages must contain both tur and eng, got: " + detected.languages);

        const QString savedXdg = qEnvironmentVariable("XDG_CONFIG_HOME");
        const QString cfgFresh = tmpDir + "/cfg_fresh";
        qputenv("XDG_CONFIG_HOME", cfgFresh.toUtf8());
        require(hyprcapture::plasma::ensureDefaultConfigFile(), "ensureDefaultConfigFile fresh failed");
        const auto loadedFresh = hyprcapture::plasma::loadDaemonConfig();
        require(loadedFresh.defaults.ocr.mode == "both", "fresh config ocr.mode != both");
        require(loadedFresh.defaults.ocr.languages.find("tur") != std::string::npos &&
                loadedFresh.defaults.ocr.languages.find("eng") != std::string::npos,
                "fresh config ocr.languages missing tur/eng");

        // Legacy untouched default config upgrade
        const QString cfgLegacy = tmpDir + "/cfg_legacy";
        qputenv("XDG_CONFIG_HOME", cfgLegacy.toUtf8());
        const auto legacyPath = hyprcapture::plasma::configFilePath();
        std::filesystem::create_directories(legacyPath.parent_path());
        {
            std::ofstream out(legacyPath, std::ios::binary | std::ios::trunc);
            out << "# PlasmaCapture configuration (KDE Plasma 6 port of HyprCapture)\n"
                << "# Every HyprCapture option is supported as key = value.\n\n"
                << "[General]\n"
                << "default_mode = region\n"
                << "fullscreen_scope = all\n"
                << "overlay_scope = fix\n"
                << "fusion_mode = true\n"
                << "window_background = follow-system\n"
                << "window_border = keep\n"
                << "window_shadow = keep\n"
                << "save = true\n"
                << "clipboard = true\n"
                << "show_thumbnail = true\n"
                << "screenshot_notification = true\n"
                << "notification_backend = system\n"
                << "include_cursor = false\n"
                << "remember_settings = false\n"
                << "allow_quick = true\n"
                << "language = auto\n"
                << "save_dir = $XDG_PICTURES_DIR/Screenshots\n"
                << "filename_template = Screenshot-%Y-%m-%d-%H%M%S.png\n\n"
                << "[Recording]\n"
                << "record_save_dir = $XDG_VIDEOS_DIR/Screenrecords\n"
                << "record_filename_template = Recording-%Y-%m-%d-%H%M%S.mp4\n"
                << "record_format = mp4\n"
                << "record_transparent_format = webm\n"
                << "record_fps = 30\n"
                << "record_codec = auto\n"
                << "record_preset = veryfast\n"
                << "record_audio = off\n"
                << "record_countdown_seconds = 0\n\n"
                << "[Thumbnail]\n"
                << "thumbnail_timeout_ms = 5000\n"
                << "thumbnail_monitor = active\n"
                << "thumbnail_position = bottom_right\n"
                << "thumbnail_animation = true\n\n"
                << "[OCR]\n"
                << "# ocr_mode: off, capture, text_layer, both\n"
                << "ocr_mode = off\n"
                << "ocr_engine = tesseract\n"
                << "ocr_languages = eng+tur\n"
                << "ocr_timeout = 30\n";
        }
        require(hyprcapture::plasma::ensureDefaultConfigFile(), "ensureDefaultConfigFile legacy upgrade failed");
        const auto loadedLegacy = hyprcapture::plasma::loadDaemonConfig();
        require(loadedLegacy.defaults.ocr.mode == "both", "legacy untouched config was not upgraded to ocr_mode=both");

        // User-customized config with ocr_mode = off must be preserved!
        const QString cfgCustom = tmpDir + "/cfg_custom";
        qputenv("XDG_CONFIG_HOME", cfgCustom.toUtf8());
        const auto customPath = hyprcapture::plasma::configFilePath();
        std::filesystem::create_directories(customPath.parent_path());
        {
            std::ofstream out(customPath, std::ios::binary | std::ios::trunc);
            out << "[General]\nsave_dir = /tmp/custom-shots\n[OCR]\nocr_mode = off\n";
        }
        require(hyprcapture::plasma::ensureDefaultConfigFile(), "ensureDefaultConfigFile custom failed");
        const auto loadedCustom = hyprcapture::plasma::loadDaemonConfig();
        require(loadedCustom.defaults.ocr.mode == "off", "user-customized ocr_mode=off was overwritten!");

        if (!savedXdg.isEmpty()) qputenv("XDG_CONFIG_HOME", savedXdg.toUtf8());
        else qunsetenv("XDG_CONFIG_HOME");
        std::cout << "[PASS] Config defaults, legacy upgrade, and custom preservation verified (detected="
                  << detected.engine << " " << detected.languages << ")" << std::endl;
    }

    // 2. Turkish i18n verification
    {
        const auto langs = hyprcapture::ui::availableUiLanguages();
        require(langs.contains(QStringLiteral("tr")), "availableUiLanguages() missing 'tr'");

        qunsetenv("HYPRCAPTURE_LANGUAGE");
        qputenv("LANG", "tr_TR.UTF-8");
        qputenv("LC_ALL", "tr_TR.UTF-8");
        const QString autoSel = hyprcapture::ui::installUiTranslations(QStringLiteral("auto"));
        require(autoSel == QStringLiteral("tr"), "installUiTranslations('auto') under tr_TR.UTF-8 returned: " + autoSel.toStdString());
        require(hyprcapture::ui::activeUiLanguage() == QStringLiteral("tr"), "activeUiLanguage() != 'tr'");

        const std::vector<std::string> keys = {
            "Read text (OCR)",
            "Annotate",
            "Include cursor",
            "Reading text...",
            "Text copied",
            "Could not copy text to the clipboard",
            "OCR engine is unavailable. Install tesseract to read text from screen.",
            "Live text (O)",
            "Copy all text",
            "Save",
            "Cancel",
        };
        for (const auto& k : keys) {
            const QString translated = hyprcapture::ui::uiText(k.c_str());
            require(!translated.isEmpty(), "empty TR translation for: " + k);
            require(translated.toStdString() != k, "untranslated TR string for: " + k);
        }
        std::cout << "[PASS] Turkish i18n verified (auto -> tr, all " << keys.size() << " tested keys translated)" << std::endl;
    }

    // 3. OCR + Word bounding boxes + LiveTextLayout + AnnotationEditor
    {
        const QImage ocrImg = makeOcrTestImage();
        const QString ocrPng = tmpDir + "/unit_ocr.png";
        require(ocrImg.save(ocrPng, "PNG"), "save unit_ocr.png");

        const auto detected = hyprcapture::plasma::detectOcrDefaults();
        hyprcapture::OcrConfig ocrCfg;
        ocrCfg.mode = "both";
        ocrCfg.engine = detected.engine;
        ocrCfg.languages = detected.languages;
        ocrCfg.timeout = 30;

        const auto resp = hyprcapture::runOcrEngine(ocrPng.toStdString(), ocrCfg);
        require(static_cast<bool>(resp), "runOcrEngine failed: " + resp.error);
        const std::string joined = hyprcapture::joinOcrText(resp.results);
        require(joined.find("PlasmaCapture") != std::string::npos, "OCR missing PlasmaCapture: " + joined);
        require(joined.find("Ekran") != std::string::npos, "OCR missing Ekran: " + joined);
        require(joined.find("Okuma") != std::string::npos, "OCR missing Okuma: " + joined);
        require(joined.find("Hello") != std::string::npos && joined.find("2026") != std::string::npos,
                "OCR missing Hello/2026: " + joined);
        for (const char* ch : {"ğ", "ü", "ş", "ö", "ç", "ı", "İ", "Ğ", "Ü", "Ş", "Ö", "Ç"}) {
            require(joined.find(ch) != std::string::npos,
                    std::string("OCR missing Turkish char '") + ch + "' in: " + joined);
        }
        std::size_t totalWords = 0;
        for (const auto& line : resp.results) {
            totalWords += line.words.size();
            for (const auto& w : line.words) {
                require(w.poly.size() == 4, "word poly does not have 4 vertices");
                double minX = 1e9, maxX = -1e9, minY = 1e9, maxY = -1e9;
                for (const auto& pt : w.poly) {
                    minX = std::min(minX, pt.x); maxX = std::max(maxX, pt.x);
                    minY = std::min(minY, pt.y); maxY = std::max(maxY, pt.y);
                }
                require(maxX > minX && maxY > minY, "degenerate word bounding box");
                require(minX >= -2 && minY >= -2 && maxX <= ocrImg.width() + 2 && maxY <= ocrImg.height() + 2,
                        "word box out of image bounds");
            }
        }
        require(totalWords >= 8, "expected >= 8 OCR word boxes, got " + std::to_string(totalWords));

        hyprcapture::ui::LiveTextLayout layout;
        layout.setResults(resp.results);
        require(!layout.text.isEmpty() && layout.runs.size() >= 3, "LiveTextLayout failed to build runs");
        const QString copiedAll = layout.copiedText(0, layout.text.size());
        require(copiedAll.contains(QString::fromUtf8("ğüşöçı")) && copiedAll.contains(QStringLiteral("PlasmaCapture")),
                "LiveTextLayout::copiedText missing expected text");
        // Verify word hit-testing on the first word of run 0
        require(!layout.runs[0].words.empty(), "LiveTextLayout run 0 has no words");
        const QPointF samplePt = layout.runs[0].area.boundingRect().center();
        const auto [wb, we] = layout.wordAt(samplePt);
        require(we > wb, "LiveTextLayout::wordAt failed to select word at run center");
        require(!layout.selection(wb, we).isEmpty(), "LiveTextLayout::selection returned empty path");

        // AnnotationEditor: toolbar OCR buttons, drawing, undo/redo, export, activateLiveText + copyAllOcrText
        AnnotationEditor editor;
        editor.resize(1120, 620);
        editor.setImage(ocrImg);
        editor.setOcrConfig(ocrCfg, hyprcapture::NotificationBackend::System, true);
        editor.show();
        processFor(200);

        require(editor.isLiveTextAvailable(), "AnnotationEditor::isLiveTextAvailable() returned false");
        auto* liveBtn = editor.findChild<QToolButton*>(QStringLiteral("annotationLiveText"));
        auto* copyAllBtn = editor.findChild<QPushButton*>(QStringLiteral("annotationOcrCopyAll"));
        require(liveBtn != nullptr && liveBtn->isVisible(), "annotationLiveText button missing or hidden");
        require(copyAllBtn != nullptr && copyAllBtn->isVisible(), "annotationOcrCopyAll button missing or hidden");

        // Select Rectangle tool (annotationTool1) and draw onto annotationCanvas
        auto* rectBtn = editor.findChild<QToolButton*>(QStringLiteral("annotationTool1"));
        auto* canvas = editor.findChild<QWidget*>(QStringLiteral("annotationCanvas"));
        require(rectBtn != nullptr && canvas != nullptr, "annotationTool1 or annotationCanvas missing");
        rectBtn->click();
        processFor(60);

        const QRect cr = editor.canvasGeometry();
        require(!cr.isEmpty(), "AnnotationEditor::canvasGeometry() is empty");
        const QPoint p1 = canvas->mapFrom(&editor, cr.center() - QPoint(120, 60));
        const QPoint p2 = canvas->mapFrom(&editor, cr.center() + QPoint(120, 60));
        QMouseEvent press(QEvent::MouseButtonPress, QPointF(p1), QPointF(canvas->mapToGlobal(p1)),
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent move(QEvent::MouseMove, QPointF(p2), QPointF(canvas->mapToGlobal(p2)),
                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent release(QEvent::MouseButtonRelease, QPointF(p2), QPointF(canvas->mapToGlobal(p2)),
                            Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(canvas, &press);
        QCoreApplication::sendEvent(canvas, &move);
        QCoreApplication::sendEvent(canvas, &release);
        processFor(100);

        const QImage edited = editor.resultImage();
        const int diffAfterDraw = countDiffPixels(ocrImg, edited);
        require(diffAfterDraw > 200, "AnnotationEditor draw did not alter resultImage (diff=" + std::to_string(diffAfterDraw) + ")");

        editor.undo();
        processFor(60);
        require(countDiffPixels(ocrImg, editor.resultImage()) == 0, "AnnotationEditor::undo did not restore original image");

        editor.redo();
        processFor(60);
        require(countDiffPixels(ocrImg, editor.resultImage()) == diffAfterDraw, "AnnotationEditor::redo did not restore drawn annotation");

        const QString exportedPng = tmpDir + "/editor_exported.png";
        require(editor.resultImage().save(exportedPng, "PNG"), "export annotated PNG failed");
        require(QFileInfo(exportedPng).size() > 1000, "exported PNG too small");

        // Trigger Live Text activation + Copy All Text against the running daemon clipboard
        editor.activateLiveText();
        processFor(1200);
        editor.copyAllOcrText();
        processFor(600);
        editor.hide();
        processFor(100);

        std::cout << "[PASS] OCR + LiveTextLayout + AnnotationEditor verified (words=" << totalWords
                  << ", drawDiffPx=" << diffAfterDraw << ")" << std::endl;
    }

    // 4b. Per-block mixed-language detection, passthrough & ALL-CAPS/soft-wrap parity (Google + Offline NLLB-200)
    {
        for (const std::string& eng : {std::string("google"), std::string("ctranslate2")}) {
            hyprcapture::TranslateConfig tc;
            tc.mode = "on";
            tc.engine = eng;
            tc.sourceLanguage = "auto";
            tc.targetLanguage = "auto";
            tc.model = "nllb-600m";
            tc.timeout = 30;

            hyprcapture::TranslateRequest req;
            req.texts = {
                "EXPLORE THE WILD MOUNTAINS",
                "Özel Yaz Rehberi 2026",
                "Select words on your capture\nto translate them offline.",
            };
            req.sourceLanguage = "auto";
            req.targetLanguage = "auto";
            req.uiLocale = "tr";

            const auto resp = hyprcapture::runTranslation(tc, req);
            require(resp.ok && resp.engineUsed == eng && resp.translations.size() == 3,
                    "mixed-block translation failed for engine=" + eng + ": " + resp.error);
            const QString b0 = QString::fromStdString(resp.translations[0]).toLower();
            const QString b1 = QString::fromStdString(resp.translations[1]).trimmed();
            const QString b2 = QString::fromStdString(resp.translations[2]).trimmed();
            require(b0.contains(QStringLiteral("vahşi")) && !b0.contains(QStringLiteral("yabancı")),
                    "engine=" + eng + " ALL-CAPS block0 bad: " + resp.translations[0]);
            require(b1 == QStringLiteral("Özel Yaz Rehberi 2026"),
                    "engine=" + eng + " mixed already-Turkish block1 not preserved verbatim: " + resp.translations[1]);
            require(!b2.contains(QLatin1Char('\n')) && b2.size() >= 15,
                    "engine=" + eng + " soft-wrap block2 broken: " + resp.translations[2]);
        }
        hyprcapture::releaseTranslateCache();
        std::cout << "[PASS] Mixed-language per-block passthrough + ALL-CAPS + soft-wrap verified on both Google & offline NLLB-200" << std::endl;
    }

    // 4. Watermark (built-in activate-linux & custom PNG) + CaptureOutput
    {
        QImage base = makeColorfulGraphic(640, 360);
        QImage wmBuiltin = base.copy();
        hyprcapture::CaptureDefaults d1;
        d1.watermark = "activate-linux";
        d1.watermarkPosition = hyprcapture::WatermarkPosition::DownRight;
        d1.watermarkWidth = "25%";
        hyprcapture::ui::applyWatermark(wmBuiltin, d1);
        const int builtinDiff = countDiffPixels(base, wmBuiltin);
        require(builtinDiff > 50, "built-in activate-linux watermark did not modify image");

        const QString wmPath = tmpDir + "/wm_custom.png";
        require(makeWatermarkPng().save(wmPath, "PNG"), "save wm_custom.png");
        QImage wmCustom = base.copy();
        hyprcapture::CaptureDefaults d2;
        d2.watermark = wmPath.toStdString();
        d2.watermarkPosition = hyprcapture::WatermarkPosition::Central;
        d2.watermarkWidth = "25%";
        hyprcapture::ui::applyWatermark(wmCustom, d2);
        const int customDiff = countDiffPixels(base, wmCustom);
        require(customDiff > 50, "custom PNG watermark did not modify image");

        hyprcapture::CaptureDefaults outDef;
        outDef.save = true;
        outDef.clipboard = false;
        outDef.showThumbnail = false;
        outDef.saveDir = (tmpDir + "/out_shots").toStdString();
        outDef.filenameTemplate = "UnitOut-{window_class}.png";
        const QString plannedPath = hyprcapture::ui::plannedCaptureOutputPath(outDef, QStringLiteral("qaapp"), QStringLiteral("QAWin"));
        require(!plannedPath.isEmpty() && plannedPath.endsWith(QStringLiteral("UnitOut-qaapp.png")),
                "plannedCaptureOutputPath unexpected: " + plannedPath.toStdString());
        const auto outRes = hyprcapture::ui::writeCaptureOutput(wmCustom, {}, outDef, {}, plannedPath, {});
        require(outRes.saveError.isEmpty() && !outRes.savedPath.isEmpty(), "writeCaptureOutput failed: " + outRes.saveError.toStdString());
        require(QFileInfo::exists(outRes.savedPath) && QImage(outRes.savedPath).size() == base.size(), "saved output PNG invalid");
        std::cout << "[PASS] Watermark (builtin diff=" << builtinDiff << "px, custom diff=" << customDiff
                  << "px) + CaptureOutput verified" << std::endl;
    }

    // 5. PinnedImage (PNG + JPEG) & ResultThumbnail (live LayerShellQt initialization)
    {
        const QString pinPng = tmpDir + "/unit_pin.png";
        const QString pinJpg = tmpDir + "/unit_pin.jpg";
        require(makeColorfulGraphic(240, 160).save(pinPng, "PNG"), "save unit_pin.png");
        require(makeColorfulGraphic(240, 160).save(pinJpg, "JPG", 90), "save unit_pin.jpg");

        QString err1, err2;
        std::unique_ptr<QWidget> w1(createPinnedImage(pinPng, false, &err1, QGuiApplication::primaryScreen()));
        require(w1 != nullptr && err1.isEmpty(), "createPinnedImage(PNG) failed: " + err1.toStdString());
        std::unique_ptr<QWidget> w2(createPinnedImage(pinJpg, false, &err2, QGuiApplication::primaryScreen()));
        require(w2 != nullptr && err2.isEmpty(), "createPinnedImage(JPG) failed: " + err2.toStdString());
        processFor(250);
        w1->close();
        w2->close();
        w1.reset();
        w2.reset();
        processFor(100);

        hyprcapture::CaptureDefaults thumbDef;
        thumbDef.showThumbnail = true;
        thumbDef.thumbnailTimeoutMs = 0;
        thumbDef.thumbnailAnimation = false;
        const QPixmap pm = QPixmap::fromImage(makeColorfulGraphic(240, 160));
        auto thumb = std::make_unique<ResultThumbnail>(pm, pinPng, QString{}, tmpDir, 0, false,
                                                       QGuiApplication::primaryScreen(), nullptr, thumbDef);
        thumb->show();
        processFor(250);
        require(thumb->isVisible(), "ResultThumbnail did not become visible");
        thumb->close();
        thumb.reset();
        processFor(100);
        std::cout << "[PASS] PinnedImage (PNG + JPG) & ResultThumbnail initialized cleanly on KWin 6.8.3" << std::endl;
    }

    // 6. OpenCV ScrollStitcher unit verification (synthetic multi-frame tall document)
    {
        const int W = 440;
        const int H_DOC = 1400;
        const int H_VIEW = 400;
        QImage doc(W, H_DOC, QImage::Format_RGBA8888_Premultiplied);
        doc.fill(Qt::white);
        {
            QPainter p(&doc);
            p.setRenderHint(QPainter::TextAntialiasing, true);
            QFont f(QStringLiteral("DejaVu Sans"), 16, QFont::Bold);
            p.setFont(f);
            for (int row = 0; row < 28; ++row) {
                const int y = row * 50;
                const QColor bg((row * 53 + 40) % 210 + 30, (row * 97 + 60) % 210 + 30, (row * 131 + 80) % 210 + 30);
                p.fillRect(0, y, W, 48, bg);
                p.setPen(Qt::black);
                p.drawText(QRect(16, y, W - 32, 48), Qt::AlignVCenter | Qt::AlignLeft,
                           QStringLiteral("ROW %1 — Unique pattern #%2 [x=%3]").arg(row + 1, 2, 10, QChar('0')).arg(row * 17 + 3).arg((row * 37) % 97));
                // Add distinct geometric marker per row to ensure zero visual ambiguity
                p.fillRect(W - 60 - (row % 5) * 14, y + 10, 26, 26, QColor(20, 20, 20));
            }
        }
        hyprcapture::ui::ScrollStitcher stitcher;
        const std::vector<int> offsets = {0, 180, 360, 540, 720, 720};
        for (std::size_t i = 0; i < offsets.size(); ++i) {
            const QImage slice = doc.copy(0, offsets[i], W, H_VIEW);
            const auto res = stitcher.append(slice, slice);
            if (i == 0) {
                require(res.status == hyprcapture::ui::ScrollStitcher::Status::Started, "ScrollStitcher frame 0 not Started");
            } else if (i < offsets.size() - 1) {
                require(res.status == hyprcapture::ui::ScrollStitcher::Status::Appended,
                        std::string("ScrollStitcher frame ") + std::to_string(i) + " expected Appended, got " +
                            hyprcapture::ui::ScrollStitcher::statusName(res.status));
            } else {
                require(res.status == hyprcapture::ui::ScrollStitcher::Status::Unchanged,
                        std::string("ScrollStitcher idle frame expected Unchanged, got ") +
                            hyprcapture::ui::ScrollStitcher::statusName(res.status));
            }
        }
        const QImage stitched = stitcher.image();
        require(!stitched.isNull() && stitched.width() == W && stitched.height() >= 1080 && stitched.height() <= 1160,
                "ScrollStitcher unexpected stitched size: " + std::to_string(stitched.width()) + "x" + std::to_string(stitched.height()));
        const QString stitchedPath = tmpDir + "/unit_stitched.png";
        require(stitched.save(stitchedPath, "PNG"), "save unit_stitched.png");
        std::cout << "[PASS] OpenCV ScrollStitcher verified: " << stitched.width() << "x" << stitched.height()
                  << " (expected ~440x1120, frames=" << stitcher.frameCount() << ")" << std::endl;
    }

    return 0;
}

int cmdClipWriter(int argc, char** argv) {
    QApplication app(argc, argv);
    require(argc >= 4, "usage: --clip-writer <text|image|uri|snapshot-roundtrip> <arg1> [arg2]");
    const std::string sub = argv[2];
    if (sub == "text") {
        const QString text = QString::fromUtf8(argv[3]);
        require(hyprcapture::ui::copyTextToClipboardDetached(text), "copyTextToClipboardDetached failed");
        return 0;
    }
    if (sub == "image") {
        const QImage img(QString::fromUtf8(argv[3]));
        require(!img.isNull(), "failed to load image for clipboard");
        require(hyprcapture::ui::copyImageToClipboard(img), "copyImageToClipboard failed");
        return 0;
    }
    if (sub == "uri") {
        require(hyprcapture::ui::copyFileUrlToClipboard(QString::fromUtf8(argv[3])), "copyFileUrlToClipboard failed");
        return 0;
    }
    if (sub == "snapshot-roundtrip") {
        require(argc >= 5, "snapshot-roundtrip needs <png_path> <text>");
        const QString pngPath = QString::fromUtf8(argv[3]);
        const QString text = QString::fromUtf8(argv[4]);
        require(hyprcapture::ui::copyTextToClipboardDetached(text), "initial text copy failed");
        processFor(80);
        const QString snapPath = hyprcapture::ui::saveClipboardSnapshot();
        require(!snapPath.isEmpty(), "saveClipboardSnapshot returned empty path");
        require(hyprcapture::ui::copyImageFileToClipboardDetached(pngPath, QStringLiteral("image/png"), false, snapPath),
                "copyImageFileToClipboardDetached with snapshotPath failed");
        processFor(80);
        const auto afterImg = hyprcapture::ui::captureClipboardSnapshotData();
        require(afterImg.valid && !afterImg.image.isNull(), "clipboard snapshot after image copy does not contain image");
        hyprcapture::ui::restoreClipboardSnapshot(snapPath);
        processFor(80);
        const auto afterRestore = hyprcapture::ui::captureClipboardSnapshotData();
        require(afterRestore.valid && afterRestore.text == text,
                "restoreClipboardSnapshot did not restore original UTF-8 text (got: " + afterRestore.text.toStdString() + ")");
        std::cout << "[PASS] Clipboard snapshot save/digest-match/restore roundtrip verified" << std::endl;
        return 0;
    }
    die("unknown --clip-writer subcommand: " + sub);
    return 1;
}

int cmdClipReader(int argc, char** argv) {
    QGuiApplication app(argc, argv);
    require(argc >= 4, "usage: --clip-reader <mime> <out_file>");
    const QString targetMime = QString::fromUtf8(argv[2]);
    const QString outFile = QString::fromUtf8(argv[3]);

    auto* sysClip = KSystemClipboard::instance();
    require(sysClip != nullptr, "KSystemClipboard::instance() is null");

    int exitCode = 1;
    QElapsedTimer timer;
    timer.start();
    auto* pollTimer = new QTimer(&app);
    pollTimer->setInterval(25);

    auto finish = [&](const QByteArray& payload, const QStringList& formats) {
        pollTimer->stop();
        QFile out(outFile);
        require(out.open(QIODevice::WriteOnly | QIODevice::Truncate), "could not write clip reader out file");
        out.write(payload);
        out.close();

        QJsonArray fmts;
        for (const auto& f : formats) fmts.append(f);
        QJsonObject res{
            {"formats", fmts},
            {"bytes", static_cast<qint64>(payload.size())},
        };
        std::cout << QJsonDocument(res).toJson(QJsonDocument::Compact).toStdString() << std::endl;
        exitCode = payload.isEmpty() ? 1 : 0;
        QTimer::singleShot(80, &app, &QCoreApplication::quit);
    };

    QObject::connect(pollTimer, &QTimer::timeout, &app, [&] {
        QGuiApplication::sync();
        QStringList formats;
        QByteArray payload;
        if (const QMimeData* mime = sysClip->mimeData(QClipboard::Clipboard)) {
            formats = mime->formats();
            if (mime->hasFormat(targetMime)) {
                payload = mime->data(targetMime);
            } else if ((targetMime == QLatin1String("text/plain;charset=utf-8") || targetMime == QLatin1String("text/plain")) && mime->hasText()) {
                payload = mime->text().toUtf8();
            }
        }
        if (!payload.isEmpty() || timer.elapsed() >= 2000)
            finish(payload, formats);
    });
    pollTimer->start();
    app.exec();
    return exitCode;
}

class ScrollTestWindow final : public QWidget {
  public:
    ScrollTestWindow(bool transparent, QString readyFile, QString scrollLog)
        : m_transparent(transparent), m_readyFile(std::move(readyFile)), m_scrollLog(std::move(scrollLog)) {
        setWindowTitle(transparent ? QStringLiteral("PlasmaCaptureQA-Transparent") : QStringLiteral("PlasmaCaptureQA-Scroll"));
        if (transparent) {
            setWindowFlags(Qt::FramelessWindowHint | Qt::Window);
            setAttribute(Qt::WA_TranslucentBackground, true);
        }
        resize(520, 440);
    }

  protected:
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        p.setRenderHint(QPainter::TextAntialiasing, true);
        if (m_transparent) {
            p.setCompositionMode(QPainter::CompositionMode_Source);
            p.fillRect(rect(), Qt::transparent);
            p.setCompositionMode(QPainter::CompositionMode_SourceOver);
            // Outer semi-transparent halo (alpha ~ 128) + inner opaque white card leaving corners alpha==0
            p.setPen(Qt::NoPen);
            p.setBrush(QColor(30, 120, 220, 128));
            p.drawRoundedRect(rect().adjusted(30, 30, -30, -30), 40, 40);
            p.setBrush(QColor(255, 255, 255, 255));
            p.drawRoundedRect(rect().adjusted(60, 60, -60, -60), 20, 20);
            p.setPen(Qt::black);
            p.setFont(QFont(QStringLiteral("DejaVu Sans"), 22));
            p.drawText(rect().adjusted(80, 90, -80, -240), Qt::AlignLeft | Qt::AlignVCenter, QString::fromUtf8("PlasmaCapture Test"));
            p.drawText(rect().adjusted(80, 180, -80, -150), Qt::AlignLeft | Qt::AlignVCenter, QString::fromUtf8("ğüşöçı İĞÜŞÖÇ"));
            p.drawText(rect().adjusted(80, 270, -80, -70), Qt::AlignLeft | Qt::AlignVCenter, QString::fromUtf8("Hello World 2026"));
        } else {
            p.fillRect(rect(), Qt::white);
            QFont f(QStringLiteral("DejaVu Sans"), 15, QFont::Bold);
            p.setFont(f);
            for (int row = 0; row < 50; ++row) {
                const int y = row * 48 - m_scrollY;
                if (y + 48 < 0 || y > height())
                    continue;
                const QColor bg((row * 47 + 45) % 190 + 50, (row * 89 + 70) % 190 + 50, (row * 137 + 90) % 190 + 50);
                p.fillRect(0, y, width(), 46, bg);
                p.setPen(Qt::black);
                p.drawText(QRect(18, y, width() - 90, 46), Qt::AlignVCenter | Qt::AlignLeft,
                           QStringLiteral("ROW %1 — PlasmaCapture Scroll #%2").arg(row + 1, 2, 10, QChar('0')).arg(row * 13 + 7));
                p.fillRect(width() - 74 + (row % 4) * 14, y + 10, 18, 24, QColor(15, 15, 15));
            }
        }
        if (!m_notifiedReady) {
            m_notifiedReady = true;
            QFile f(m_readyFile);
            if (f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                f.write(QStringLiteral("READY %1\n").arg(getpid()).toUtf8());
                f.close();
            }
        }
    }

    void wheelEvent(QWheelEvent* ev) override {
        const int dy = ev->angleDelta().y();
        const int step = dy != 0 ? -dy : -ev->pixelDelta().y();
        const int deltaPx = step != 0 ? std::clamp(step, -180, 180) : 90;
        m_scrollY = std::clamp(m_scrollY + deltaPx, 0, 50 * 48 - height());
        if (!m_scrollLog.isEmpty()) {
            QFile f(m_scrollLog);
            if (f.open(QIODevice::WriteOnly | QIODevice::Append)) {
                f.write(QStringLiteral("wheel dy=%1 scrollY=%2\n").arg(dy).arg(m_scrollY).toUtf8());
                f.close();
            }
        }
        update();
        ev->accept();
    }

  private:
    bool m_transparent = false;
    QString m_readyFile;
    QString m_scrollLog;
    int m_scrollY = 0;
    bool m_notifiedReady = false;
};

int cmdTestWindow(int argc, char** argv) {
    QApplication app(argc, argv);
    require(argc >= 5, "usage: --test-window <transparent|scroll> <ready_file> <scroll_log>");
    const bool transparent = std::string(argv[2]) == "transparent";
    ScrollTestWindow w(transparent, QString::fromUtf8(argv[3]), QString::fromUtf8(argv[4]));
    w.show();
    return app.exec();
}

int cmdLiveScroll(int argc, char** argv) {
    qputenv("QT_WAYLAND_SHELL_INTEGRATION", "layer-shell");
    qputenv("HYPRCAPTURE_REDUCED_MOTION", "1");
    QApplication app(argc, argv);
    require(argc >= 9, "usage: --live-scroll <uuid> <x> <y> <w> <h> <out_png> <mode:window|region>");
    const QString uuid = QString::fromUtf8(argv[2]);
    const QRect targetRect(std::atoi(argv[3]), std::atoi(argv[4]), std::atoi(argv[5]), std::atoi(argv[6]));
    const QString outPng = QString::fromUtf8(argv[7]);
    const bool regionMode = std::string(argv[8]) == "region";

    // Host ScrollCaptureController inside a real LayerShellQt LayerOverlay parent (matching CaptureOverlay)
    QScreen* screen = QGuiApplication::screenAt(targetRect.center());
    if (!screen) screen = QGuiApplication::primaryScreen();
    QWidget overlay;
    overlay.setWindowFlags(Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
    overlay.setAttribute(Qt::WA_TranslucentBackground, true);
    overlay.setGeometry(screen ? screen->geometry() : QRect(0, 0, 1920, 1080));
    overlay.winId();
    if (screen && overlay.windowHandle()) overlay.windowHandle()->setScreen(screen);
    if (auto* lw = LayerShellQt::Window::get(overlay.windowHandle())) {
        if (screen) lw->setScreen(screen);
        lw->setLayer(LayerShellQt::Window::LayerOverlay);
        lw->setAnchors(LayerShellQt::Window::Anchors{LayerShellQt::Window::AnchorTop} | LayerShellQt::Window::AnchorBottom |
                       LayerShellQt::Window::AnchorLeft | LayerShellQt::Window::AnchorRight);
        lw->setExclusiveZone(-1);
        lw->setKeyboardInteractivity(LayerShellQt::Window::KeyboardInteractivityExclusive);
        lw->setDesiredSize(QSize(0, 0));
    }
    overlay.show();
    processFor(150);

    hyprcapture::ui::ScrollCaptureController controller(&overlay);
    bool didBegin = false;
    bool didComplete = false;
    QString failReason;
    QImage completedImg;
    int maxCaptures = 0;
    QSize lastSize;

    QObject::connect(&controller, &hyprcapture::ui::ScrollCaptureController::began, [&] { didBegin = true; });
    QObject::connect(&controller, &hyprcapture::ui::ScrollCaptureController::completed, [&](const QImage& img) {
        didComplete = true;
        completedImg = img;
    });
    QObject::connect(&controller, &hyprcapture::ui::ScrollCaptureController::failed, [&](const QString& r) { failReason = r; });
    QObject::connect(&controller, &hyprcapture::ui::ScrollCaptureController::progress, [&](const QSize& sz, int caps) {
        lastSize = sz;
        maxCaptures = std::max(maxCaptures, caps);
    });

    QString err;
    require(controller.prepare(targetRect, err, regionMode ? QString{} : uuid),
            "ScrollCaptureController::prepare failed: " + err.toStdString());
    controller.start();
    processFor(350);

    // Trigger scroll via ScrollCaptureController::scroll() (exact sign convention as AnnotationEditor wheelEvent:
    // Qt angleDelta().y() = -120 => delta = +15.0, discrete = +120 -> Wayland wl_pointer::axis +15.0 = scroll down)
    const QPointF center = QPointF(targetRect.center());
    controller.scroll(center, 15.0, 120, false, false);
    // Wait for begin + input_ready + passthrough mask + baseline + first scroll tick
    for (int i = 0; i < 40 && !didBegin && failReason.isEmpty(); ++i)
        processFor(50);

    // Send 4 more scroll ticks spaced 320ms apart so KWin streams frames and ScrollStitcher aligns smoothly
    for (int tick = 0; tick < 4 && failReason.isEmpty(); ++tick) {
        processFor(320);
        controller.scroll(center, 15.0, 120, false, false);
    }
    // Let idle heartbeat deliver Unchanged frame(s)
    processFor(600);

    controller.finish();
    for (int i = 0; i < 60 && !didComplete && failReason.isEmpty(); ++i)
        processFor(50);

    if (!completedImg.isNull())
        completedImg.save(outPng, "PNG");

    QJsonObject stats{
        {"began", didBegin},
        {"completed", didComplete},
        {"failed", failReason},
        {"captures", maxCaptures},
        {"width", completedImg.width()},
        {"height", completedImg.height()},
        {"lastWidth", lastSize.width()},
        {"lastHeight", lastSize.height()},
        {"layoutOutputHeight", controller.resultLayout().outputHeight()},
        {"initialHeight", controller.originalFirstFrame().height()},
    };
    std::cout << QJsonDocument(stats).toJson(QJsonDocument::Compact).toStdString() << std::endl;

    overlay.close();
    processFor(100);
    return (didBegin && didComplete && failReason.isEmpty() && !completedImg.isNull()) ? 0 : 1;
}

int cmdRegionShot(int argc, char** argv) {
    qputenv("QT_WAYLAND_SHELL_INTEGRATION", "layer-shell");
    qputenv("HYPRCAPTURE_REDUCED_MOTION", "1");
    QApplication app(argc, argv);
    require(argc >= 3, "usage: --region-shot <session_json_file>");
    QFile sf(QString::fromUtf8(argv[2]));
    require(sf.open(QIODevice::ReadOnly), "failed to open region session json");
    const QString sessionJson = QString::fromUtf8(sf.readAll());
    sf.close();

    hyprcapture::CaptureDefaults defaults;
    defaults.mode = hyprcapture::CaptureMode::Region;
    defaults.save = true;
    defaults.clipboard = false;
    defaults.showThumbnail = false;
    defaults.screenshotNotification = false;

    CaptureOverlay overlay(defaults, false, false, false, sessionJson);
    overlay.show();
    overlay.raise();
    overlay.activateWindow();

    QTimer::singleShot(150, &overlay, [&] {
        // Drag a 400x240 region rectangle inside the 1160x480 monitor image
        const QPoint p1(120, 60);
        const QPoint p2(519, 299);
        QMouseEvent press(QEvent::MouseButtonPress, QPointF(p1), QPointF(overlay.mapToGlobal(p1)),
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent move(QEvent::MouseMove, QPointF(p2), QPointF(overlay.mapToGlobal(p2)),
                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent release(QEvent::MouseButtonRelease, QPointF(p2), QPointF(overlay.mapToGlobal(p2)),
                            Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&overlay, &press);
        QCoreApplication::sendEvent(&overlay, &move);
        QCoreApplication::sendEvent(&overlay, &release);
    });
    QTimer::singleShot(8000, &app, [&] { app.exit(2); });
    return app.exec();
}

int cmdLiveTextQa(int argc, char** argv) {
    qputenv("QT_WAYLAND_SHELL_INTEGRATION", "layer-shell");
    qputenv("HYPRCAPTURE_REDUCED_MOTION", "1");
    qputenv("LANG", "tr_TR.UTF-8");
    qputenv("LC_ALL", "tr_TR.UTF-8");
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("plasmacapture-qa"));
    app.setQuitOnLastWindowClosed(false);
    require(argc >= 4, "usage: --live-text-qa <screenshot_out_png> <region_ocr_session_json>");
    const QString screenshotOut = QString::fromUtf8(argv[2]);
    const QString overlaySessionPath = QString::fromUtf8(argv[3]);

    // Ensure Turkish UI labels are active for the floating Copy / Copy All bubble
    const QString installedLang = hyprcapture::ui::installUiTranslations(QStringLiteral("tr"));
    require(installedLang == QStringLiteral("tr"), "installUiTranslations('tr') failed");

    const QImage ocrImg = makeOcrTestImage();
    const auto detected = hyprcapture::plasma::detectOcrDefaults();
    hyprcapture::OcrConfig ocrCfg;
    ocrCfg.mode = "both";
    ocrCfg.engine = detected.engine;
    ocrCfg.languages = detected.languages;
    ocrCfg.timeout = 30;

    // Helper: map image pixel coordinate to LiveTextLayer local coordinate via editor.canvasGeometry()
    auto imgToLayer = [](AnnotationEditor& ed, QWidget* layer, const QSize& imgSz, const QPointF& imgPt) -> QPointF {
        const QRect cr = ed.canvasGeometry();
        const double vx = cr.left() + (imgPt.x() / std::max(1, imgSz.width())) * cr.width();
        const double vy = cr.top() + (imgPt.y() / std::max(1, imgSz.height())) * cr.height();
        return QPointF(layer->mapFrom(&ed, QPoint(qRound(vx), qRound(vy))));
    };

    // Helper: locate exact word bounding box in image pixel coordinates from LiveTextLayout
    auto findWordImageRect = [](const hyprcapture::ui::LiveTextLayout& layout, const QString& target) -> QRectF {
        for (const auto& run : layout.runs) {
            for (const auto& w : run.words) {
                const QString wt = layout.text.mid(w.begin, w.end - w.begin).trimmed();
                if (wt == target) {
                    const QPointF tl = run.fromUnit.map(QPointF(w.x0, 0.0));
                    const QPointF tr = run.fromUnit.map(QPointF(w.x1, 0.0));
                    const QPointF br = run.fromUnit.map(QPointF(w.x1, 1.0));
                    const QPointF bl = run.fromUnit.map(QPointF(w.x0, 1.0));
                    const double minX = std::min({tl.x(), tr.x(), br.x(), bl.x()});
                    const double maxX = std::max({tl.x(), tr.x(), br.x(), bl.x()});
                    const double minY = std::min({tl.y(), tr.y(), br.y(), bl.y()});
                    const double maxY = std::max({tl.y(), tr.y(), br.y(), bl.y()});
                    return QRectF(minX, minY, maxX - minX, maxY - minY);
                }
            }
        }
        return {};
    };

    auto clearDaemonClipboard = [] {
        (void)hyprcapture::plasma::sendDaemonRequest("{\"command\":\"clipboard_clear\"}", 3000, false);
    };

    auto readDaemonClipboardText = []() -> QString {
        const auto snap = hyprcapture::ui::captureClipboardSnapshotData();
        return snap.valid ? snap.text : QString{};
    };

    // === Part A: AnnotationEditor + LiveTextLayer direct interactive selection QA ===
    {
        AnnotationEditor editor;
        editor.resize(1240, 660);
        editor.setImage(ocrImg);
        editor.setOcrConfig(ocrCfg, hyprcapture::NotificationBackend::System, true);
        bool confirmFired = false;
        QObject::connect(&editor, &AnnotationEditor::confirmRequested, [&] { confirmFired = true; });
        editor.show();
        processFor(150);

        // Immediately activate Live Text and verify geometry, visibility, and stacking order
        editor.activateLiveText();
        processFor(60);

        auto* canvas = editor.findChild<QWidget*>(QStringLiteral("annotationCanvas"));
        auto* liveText = editor.findChild<hyprcapture::ui::LiveTextLayer*>(QStringLiteral("liveTextLayer"));
        require(canvas != nullptr && liveText != nullptr, "annotationCanvas or liveTextLayer missing");
        require(editor.isLiveTextAvailable() && editor.isLiveTextOn(), "AnnotationEditor Live Text not active after activateLiveText()");
        require(liveText->isVisible(), "liveTextLayer not visible after activateLiveText()");
        require(liveText->width() > 500 && liveText->height() > 300,
                "liveTextLayer has stale/empty geometry: " + std::to_string(liveText->width()) + "x" + std::to_string(liveText->height()));
        require(!liveText->testAttribute(Qt::WA_TransparentForMouseEvents), "liveTextLayer is still mouse-transparent");
        require(liveText->parentWidget() == canvas, "liveTextLayer is not child of annotationCanvas");

        // Verify liveText is raised above any sibling widgets inside canvas
        QWidget* topCanvasChild = nullptr;
        for (QObject* obj : canvas->children()) {
            if (auto* w = qobject_cast<QWidget*>(obj)) topCanvasChild = w;
        }
        require(topCanvasChild == liveText, "liveTextLayer is not raised to top of annotationCanvas");

        // Wait for real Tesseract OCR to finish
        bool gotRecognized = false;
        QObject::connect(liveText, &hyprcapture::ui::LiveTextLayer::recognized, [&] { gotRecognized = true; });
        for (int i = 0; i < 160 && (liveText->busy() || liveText->textLayout().runs.empty()); ++i)
            processFor(50);
        require(!liveText->busy() && !liveText->textLayout().runs.empty(),
                "LiveTextLayer OCR did not produce recognized runs (gotRecognized=" + std::to_string(gotRecognized) + ")");

        const auto& layout = liveText->textLayout();
        const QRectF rEkran = findWordImageRect(layout, QStringLiteral("Ekran"));
        const QRectF rOkuma = findWordImageRect(layout, QStringLiteral("Okuma"));
        const QRectF rHello = findWordImageRect(layout, QStringLiteral("Hello"));
        const QRectF rWorld = findWordImageRect(layout, QStringLiteral("World"));
        const QRectF rOgrenci = findWordImageRect(layout, QString::fromUtf8("Öğrenci"));
        require(!rEkran.isEmpty() && !rOkuma.isEmpty(), "OCR words 'Ekran'/'Okuma' not found in LiveTextLayout: " + layout.text.toStdString());
        require(!rHello.isEmpty() && !rWorld.isEmpty(), "OCR words 'Hello'/'World' not found in LiveTextLayout");
        require(!rOgrenci.isEmpty(), "OCR Turkish word 'Öğrenci' not found in LiveTextLayout: " + layout.text.toStdString());

        // 1. Verify hover cursor changes to Qt::IBeamCursor over text and Qt::ArrowCursor on blank margin
        const QPointF hoverTextPt = imgToLayer(editor, liveText, ocrImg.size(), rEkran.center());
        QMouseEvent hoverOn(QEvent::MouseMove, hoverTextPt, QPointF(liveText->mapToGlobal(hoverTextPt.toPoint())),
                            Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &hoverOn);
        processFor(40);
        require(liveText->cursor().shape() == Qt::IBeamCursor,
                "expected Qt::IBeamCursor over detected text, got cursor shape " + std::to_string(static_cast<int>(liveText->cursor().shape())));

        const QPointF hoverBlankPt = imgToLayer(editor, liveText, ocrImg.size(), QPointF(10.0, 10.0));
        QMouseEvent hoverOff(QEvent::MouseMove, hoverBlankPt, QPointF(liveText->mapToGlobal(hoverBlankPt.toPoint())),
                             Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &hoverOff);
        processFor(40);
        require(liveText->cursor().shape() == Qt::ArrowCursor, "expected Qt::ArrowCursor on empty area");

        // 2. Simulate real drag selection across ONLY "Ekran Okuma" (subset of line 1!)
        const QPointF dragStart = imgToLayer(editor, liveText, ocrImg.size(), QPointF(rEkran.left() + 2.0, rEkran.center().y()));
        const QPointF dragMid = imgToLayer(editor, liveText, ocrImg.size(), QPointF((rEkran.right() + rOkuma.left()) * 0.5, rEkran.center().y()));
        const QPointF dragEnd = imgToLayer(editor, liveText, ocrImg.size(), QPointF(rOkuma.right() - 2.0, rOkuma.center().y()));
        QMouseEvent pEv(QEvent::MouseButtonPress, dragStart, QPointF(liveText->mapToGlobal(dragStart.toPoint())),
                        Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent m1Ev(QEvent::MouseMove, dragMid, QPointF(liveText->mapToGlobal(dragMid.toPoint())),
                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent m2Ev(QEvent::MouseMove, dragEnd, QPointF(liveText->mapToGlobal(dragEnd.toPoint())),
                         Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent rEv(QEvent::MouseButtonRelease, dragEnd, QPointF(liveText->mapToGlobal(dragEnd.toPoint())),
                        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &pEv);
        QCoreApplication::sendEvent(liveText, &m1Ev);
        QCoreApplication::sendEvent(liveText, &m2Ev);
        QCoreApplication::sendEvent(liveText, &rEv);
        processFor(120);

        require(editor.hasLiveTextSelection(), "AnnotationEditor::hasLiveTextSelection() false after drag");
        const QString subset = liveText->selectedText().trimmed();
        require(subset == QStringLiteral("Ekran Okuma"),
                "partial drag selection mismatch: expected 'Ekran Okuma', got '" + subset.toStdString() + "'");

        auto* bar = liveText->findChild<QFrame*>(QStringLiteral("liveTextSelectionBar"));
        auto* copyBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextCopySelection"));
        auto* copyAllBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextCopyAll"));
        require(bar != nullptr && bar->isVisible(), "liveTextSelectionBar not visible after drag selection");
        require(copyBtn != nullptr && copyBtn->isVisible(), "liveTextCopySelection button missing or hidden");
        require(copyAllBtn != nullptr && copyAllBtn->isVisible(), "liveTextCopyAll button missing or hidden");
        require(copyBtn->text() == hyprcapture::ui::uiText("Copy"), "Copy button text not localized");

        // Capture visual QA screenshot showing highlighted "Ekran Okuma" + floating Copy bubble on top of image!
        editor.repaint();
        processFor(80);
        const QPixmap grab = editor.grab();
        require(!grab.isNull() && grab.save(screenshotOut, "PNG"),
                "failed to save LiveText selection screenshot to " + screenshotOut.toStdString());

        // 3. Click floating Copy button -> clipboard must contain ONLY "Ekran Okuma", and editor MUST STAY OPEN!
        clearDaemonClipboard();
        processFor(50);
        copyBtn->click();
        processFor(120);
        require(editor.isVisible() && editor.isLiveTextOn(), "editor closed or turned off Live Text after clicking Copy");
        const QString clipAfterCopyBtn = readDaemonClipboardText();
        require(clipAfterCopyBtn == QStringLiteral("Ekran Okuma"),
                "floating Copy button copied wrong text: '" + clipAfterCopyBtn.toStdString() + "'");

        // 4. Drag a second subset ("Hello World") and press Ctrl+C -> clipboard gets ONLY "Hello World", editor stays open!
        const QPointF hStart = imgToLayer(editor, liveText, ocrImg.size(), QPointF(rHello.left() + 2.0, rHello.center().y()));
        const QPointF hEnd = imgToLayer(editor, liveText, ocrImg.size(), QPointF(rWorld.right() - 2.0, rWorld.center().y()));
        QMouseEvent hp(QEvent::MouseButtonPress, hStart, QPointF(liveText->mapToGlobal(hStart.toPoint())), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent hm(QEvent::MouseMove, hEnd, QPointF(liveText->mapToGlobal(hEnd.toPoint())), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent hr(QEvent::MouseButtonRelease, hEnd, QPointF(liveText->mapToGlobal(hEnd.toPoint())), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &hp);
        QCoreApplication::sendEvent(liveText, &hm);
        QCoreApplication::sendEvent(liveText, &hr);
        processFor(80);
        require(liveText->selectedText().trimmed() == QStringLiteral("Hello World"),
                "second drag selection mismatch: '" + liveText->selectedText().toStdString() + "'");
        clearDaemonClipboard();
        processFor(50);
        QKeyEvent ctrlC(QEvent::KeyPress, Qt::Key_C, Qt::ControlModifier);
        QCoreApplication::sendEvent(liveText, &ctrlC);
        processFor(120);
        require(editor.isVisible() && editor.isLiveTextOn(), "editor closed after Ctrl+C");
        const QString clipAfterCtrlC = readDaemonClipboardText();
        require(clipAfterCtrlC == QStringLiteral("Hello World"),
                "Ctrl+C copied wrong text: '" + clipAfterCtrlC.toStdString() + "'");

        // 5. Double-click Turkish word "Öğrenci" -> selects ONLY "Öğrenci"
        const QPointF dblPt = imgToLayer(editor, liveText, ocrImg.size(), rOgrenci.center());
        QMouseEvent dblEv(QEvent::MouseButtonDblClick, dblPt, QPointF(liveText->mapToGlobal(dblPt.toPoint())),
                          Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &dblEv);
        processFor(80);
        require(liveText->selectedText().trimmed() == QString::fromUtf8("Öğrenci"),
                "double-click word select mismatch: expected 'Öğrenci', got '" + liveText->selectedText().toStdString() + "'");

        // 6. Ctrl+A selects all text + floating Copy All button copies full multi-line Turkish+English text
        QKeyEvent ctrlA(QEvent::KeyPress, Qt::Key_A, Qt::ControlModifier);
        QCoreApplication::sendEvent(liveText, &ctrlA);
        processFor(80);
        const QString allSel = liveText->selectedText();
        require(allSel.contains(QStringLiteral("PlasmaCapture")) && allSel.contains(QString::fromUtf8("ğüşöçı")) &&
                allSel.contains(QStringLiteral("Hello World 2026")),
                "Ctrl+A did not select full text: '" + allSel.toStdString() + "'");
        clearDaemonClipboard();
        processFor(50);
        copyAllBtn->click();
        processFor(120);
        const QString clipAll = readDaemonClipboardText();
        require(clipAll.contains(QStringLiteral("PlasmaCapture")) && clipAll.contains(QString::fromUtf8("ğüşöçı")) &&
                clipAll.contains(QStringLiteral("Hello World 2026")),
                "Copy All button did not copy full text: '" + clipAll.toStdString() + "'");
        require(editor.isVisible() && editor.isLiveTextOn(), "editor closed after Copy All");

        // 7. Return key while LiveText is on must NOT confirm/close the editor
        QKeyEvent retEv(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &retEv);
        processFor(60);
        require(!confirmFired && editor.isVisible(), "Return key prematurely confirmed editor while Live Text active");

        // 8. Esc once clears selection while keeping Live Text on; Esc twice turns Live Text off cleanly
        QKeyEvent esc1(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &esc1);
        processFor(80);
        require(!editor.hasLiveTextSelection() && editor.isLiveTextOn(), "first Esc did not clear selection while keeping Live Text on");
        require(!bar->isVisible(), "selection bar remained visible after clearing selection");

        QKeyEvent esc2(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &esc2);
        processFor(80);
        require(!editor.isLiveTextOn(), "second Esc did not turn Live Text off");

        editor.hide();
        processFor(60);
        std::cout << "[PASS] AnnotationEditor + LiveTextLayer interactive selection verified (hover IBeam, partial drag 'Ekran Okuma' + floating Copy, 'Hello World' + Ctrl+C, dbl-click 'Öğrenci', Ctrl+A + Copy All, Esc clear->exit, screenshot saved)" << std::endl;
    }

    // === Part B: CaptureOverlay (`plasmacapture open`) OCR (`O`) toolbar toggle -> region drag -> interactive Live Text! ===
    {
        QFile sf(overlaySessionPath);
        require(sf.open(QIODevice::ReadOnly), "failed to open overlay OCR session json");
        const QString sessionJson = QString::fromUtf8(sf.readAll());
        sf.close();

        hyprcapture::CaptureDefaults defaults;
        defaults.mode = hyprcapture::CaptureMode::Region;
        defaults.save = false;
        defaults.clipboard = true;
        defaults.showThumbnail = false;
        defaults.screenshotNotification = false;
        defaults.inPlaceEditToolbar = false;
        defaults.ocr.mode = "capture"; // deliberately 'capture' to verify CaptureOverlay upgrades to 'both' for interactive selection!
        defaults.ocr.engine = detected.engine;
        defaults.ocr.languages = detected.languages;

        CaptureOverlay overlay(defaults, false, false, false, sessionJson, nullptr, nullptr, false, false);
        overlay.show();
        overlay.raise();
        overlay.activateWindow();
        processFor(150);

        QPushButton* ocrToggle = nullptr;
        for (auto* btn : overlay.findChildren<QPushButton*>(QStringLiteral("captureActionButton"))) {
            if (btn->property("captureAction").toString() == QLatin1String("ocr")) {
                ocrToggle = btn;
                break;
            }
        }
        require(ocrToggle != nullptr && ocrToggle->isVisible() && ocrToggle->isCheckable(),
                "CaptureOverlay OCR (O) toggle button missing or hidden");
        ocrToggle->click();
        processFor(80);
        require(ocrToggle->isChecked(), "CaptureOverlay OCR toggle did not check on click");

        // Drag a region covering the text on the frozen monitor image and release
        const QPoint p1(20, 20);
        const QPoint p2(1140, 460);
        QMouseEvent press(QEvent::MouseButtonPress, QPointF(p1), QPointF(overlay.mapToGlobal(p1)), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent move(QEvent::MouseMove, QPointF(p2), QPointF(overlay.mapToGlobal(p2)), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent release(QEvent::MouseButtonRelease, QPointF(p2), QPointF(overlay.mapToGlobal(p2)), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&overlay, &press);
        QCoreApplication::sendEvent(&overlay, &move);
        QCoreApplication::sendEvent(&overlay, &release);
        processFor(200);

        // Must stay open in-place with Live Text active (NOT blindly exit!)
        require(overlay.isVisible() && overlay.isEditing(), "CaptureOverlay with OCR toggle did not enter in-place interactive Live Text mode");
        auto* ed = overlay.findChild<AnnotationEditor*>(QStringLiteral("inPlaceEditor"));
        require(ed != nullptr && ed->isVisible() && ed->isLiveTextOn(), "CaptureOverlay AnnotationEditor Live Text not active after region drag");

        auto* lt = ed->findChild<hyprcapture::ui::LiveTextLayer*>(QStringLiteral("liveTextLayer"));
        require(lt != nullptr && lt->isVisible() && lt->width() > 300 && lt->height() > 200, "CaptureOverlay LiveTextLayer invalid geometry");

        for (int i = 0; i < 160 && (lt->busy() || lt->textLayout().runs.empty()); ++i)
            processFor(50);
        require(!lt->busy() && !lt->textLayout().runs.empty(), "CaptureOverlay LiveTextLayer OCR produced no runs");

        // Verify partial selection + Ctrl+C through CaptureOverlay (ensuring CaptureOverlay doesn't hijack keys!)
        const QRectF rEkran = findWordImageRect(lt->textLayout(), QStringLiteral("Ekran"));
        const QRectF rOkuma = findWordImageRect(lt->textLayout(), QStringLiteral("Okuma"));
        require(!rEkran.isEmpty() && !rOkuma.isEmpty(), "CaptureOverlay LiveTextLayer missing 'Ekran'/'Okuma'");
        const QSize regionSz(p2.x() - p1.x() + 1, p2.y() - p1.y() + 1);
        const QPointF sPt = imgToLayer(*ed, lt, regionSz, QPointF(rEkran.left() + 2.0, rEkran.center().y()));
        const QPointF ePt = imgToLayer(*ed, lt, regionSz, QPointF(rOkuma.right() - 2.0, rOkuma.center().y()));
        QMouseEvent lp(QEvent::MouseButtonPress, sPt, QPointF(lt->mapToGlobal(sPt.toPoint())), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent lm(QEvent::MouseMove, ePt, QPointF(lt->mapToGlobal(ePt.toPoint())), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent lr(QEvent::MouseButtonRelease, ePt, QPointF(lt->mapToGlobal(ePt.toPoint())), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(lt, &lp);
        QCoreApplication::sendEvent(lt, &lm);
        QCoreApplication::sendEvent(lt, &lr);
        processFor(80);
        require(lt->selectedText().trimmed() == QStringLiteral("Ekran Okuma"),
                "CaptureOverlay LiveText drag mismatch: '" + lt->selectedText().toStdString() + "'");

        clearDaemonClipboard();
        processFor(50);
        // Send Ctrl+C to CaptureOverlay itself to verify keyPressEvent forwards it to LiveTextLayer without closing!
        QKeyEvent ovCtrlC(QEvent::KeyPress, Qt::Key_C, Qt::ControlModifier);
        QCoreApplication::sendEvent(&overlay, &ovCtrlC);
        processFor(120);
        require(overlay.isVisible() && ed->isLiveTextOn(), "CaptureOverlay closed on Ctrl+C during Live Text");
        const QString ovClip = readDaemonClipboardText();
        require(ovClip == QStringLiteral("Ekran Okuma"),
                "CaptureOverlay forwarded Ctrl+C copied wrong text: '" + ovClip.toStdString() + "'");

        // Send Return to CaptureOverlay while Live Text is on -> must NOT close/export!
        QKeyEvent ovRet(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
        QCoreApplication::sendEvent(&overlay, &ovRet);
        processFor(80);
        require(overlay.isVisible() && ed->isLiveTextOn(), "CaptureOverlay prematurely exited on Enter during Live Text");

        // Send Esc once to CaptureOverlay -> must clear selection while staying open!
        QKeyEvent ovEsc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QCoreApplication::sendEvent(&overlay, &ovEsc);
        processFor(80);
        require(overlay.isVisible() && !ed->hasLiveTextSelection(), "CaptureOverlay Esc did not clear Live Text selection cleanly");

        overlay.hide();
        processFor(60);
        std::cout << "[PASS] CaptureOverlay (`plasmacapture open`) OCR (O) toggle -> region drag -> interactive on-image Live Text + key routing verified" << std::endl;
    }

    return 0;
}

int cmdTranslateQa(int argc, char** argv) {
    qputenv("QT_WAYLAND_SHELL_INTEGRATION", "layer-shell");
    qputenv("HYPRCAPTURE_REDUCED_MOTION", "1");
    qputenv("LANG", "tr_TR.UTF-8");
    qputenv("LC_ALL", "tr_TR.UTF-8");
    qunsetenv("HYPRCAPTURE_LANGUAGE");
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("plasmacapture-qa"));
    app.setQuitOnLastWindowClosed(false);
    require(argc >= 6, "usage: --translate-qa <card_shot_png> <overlay_shot_png> <translate_session_json> <empty_model_dir>");
    const QString cardShotOut = QString::fromUtf8(argv[2]);
    const QString overlayShotOut = QString::fromUtf8(argv[3]);
    const QString overlaySessionPath = QString::fromUtf8(argv[4]);
    const QString emptyModelDir = QString::fromUtf8(argv[5]);

    const QString installedLang = hyprcapture::ui::installUiTranslations(QStringLiteral("tr"));
    require(installedLang == QStringLiteral("tr"), "installUiTranslations('tr') failed");

    // Verify new Turkish translation UI strings are properly localized (incl. Google Cloud <-> Local toggle)
    for (const char* key : {
             "Translate", "Translate image", "Original", "Translated",
             "Copy translation", "Copy all translation", "Auto",
             "Translating…", "Translating locally…", "Translation copied", "Download local model",
             "Cloud · Google", "Local · NLLB-200", "Local",
             "Switch between free Google Translate and offline local translation",
             "Translation settings", "English", "Turkish", "German", "Japanese",
         }) {
        const QString val = hyprcapture::ui::uiText(key);
        require(!val.isEmpty() && val.toStdString() != key,
                std::string("untranslated Turkish UI key: ") + key + " -> " + val.toStdString());
    }

    const QImage trImg = makeTranslateTestImage();
    const auto detected = hyprcapture::plasma::detectOcrDefaults();
    hyprcapture::OcrConfig ocrCfg;
    ocrCfg.mode = "both";
    ocrCfg.engine = detected.engine;
    ocrCfg.languages = detected.languages;
    ocrCfg.timeout = 30;

    hyprcapture::TranslateConfig trCfg;
    trCfg.mode = "on";
    trCfg.engine = "auto";
    trCfg.sourceLanguage = "auto";
    trCfg.targetLanguage = "auto";
    trCfg.model = "nllb-600m";
    trCfg.timeout = 30;

    auto imgToLayer = [](AnnotationEditor& ed, QWidget* layer, const QSize& imgSz, const QPointF& imgPt) -> QPointF {
        const QRect cr = ed.canvasGeometry();
        const double vx = cr.left() + (imgPt.x() / std::max(1, imgSz.width())) * cr.width();
        const double vy = cr.top() + (imgPt.y() / std::max(1, imgSz.height())) * cr.height();
        return QPointF(layer->mapFrom(&ed, QPoint(qRound(vx), qRound(vy))));
    };

    auto findWordImageRect = [](const hyprcapture::ui::LiveTextLayout& layout, const QString& target) -> QRectF {
        for (const auto& run : layout.runs) {
            for (const auto& w : run.words) {
                const QString wt = layout.text.mid(w.begin, w.end - w.begin).trimmed();
                if (wt.compare(target, Qt::CaseInsensitive) == 0 ||
                    wt.contains(target, Qt::CaseInsensitive)) {
                    const QPointF tl = run.fromUnit.map(QPointF(w.x0, 0.0));
                    const QPointF tr = run.fromUnit.map(QPointF(w.x1, 0.0));
                    const QPointF br = run.fromUnit.map(QPointF(w.x1, 1.0));
                    const QPointF bl = run.fromUnit.map(QPointF(w.x0, 1.0));
                    const double minX = std::min({tl.x(), tr.x(), br.x(), bl.x()});
                    const double maxX = std::max({tl.x(), tr.x(), br.x(), bl.x()});
                    const double minY = std::min({tl.y(), tr.y(), br.y(), bl.y()});
                    const double maxY = std::max({tl.y(), tr.y(), br.y(), bl.y()});
                    return QRectF(minX, minY, maxX - minX, maxY - minY);
                }
            }
        }
        return {};
    };

    auto clearDaemonClipboard = [] {
        (void)hyprcapture::plasma::sendDaemonRequest("{\"command\":\"clipboard_clear\"}", 3000, false);
    };
    auto readDaemonClipboardText = []() -> QString {
        const auto snap = hyprcapture::ui::captureClipboardSnapshotData();
        return snap.valid ? snap.text : QString{};
    };

    // === Part A & B: AnnotationEditor + LiveTextLayer Workflow A (Card) & Workflow B (In-Place Overlay) ===
    {
        AnnotationEditor editor;
        editor.resize(1320, 780);
        editor.setImage(trImg);
        editor.setOcrConfig(ocrCfg, hyprcapture::NotificationBackend::System, true);
        editor.setTranslateConfig(trCfg);
        editor.show();
        processFor(150);

        auto* translateToolbarBtn = editor.findChild<QPushButton*>(QStringLiteral("annotationTranslate"));
        require(translateToolbarBtn != nullptr && translateToolbarBtn->isVisible(),
                "AnnotationEditor annotationTranslate toolbar button missing or hidden");

        editor.activateLiveText();
        processFor(60);
        auto* liveText = editor.findChild<hyprcapture::ui::LiveTextLayer*>(QStringLiteral("liveTextLayer"));
        require(liveText != nullptr && liveText->isVisible(), "liveTextLayer missing or hidden");

        for (int i = 0; i < 200 && (liveText->busy() || liveText->textLayout().runs.empty()); ++i)
            processFor(50);
        require(!liveText->busy() && !liveText->textLayout().runs.empty(), "LiveTextLayer OCR produced no runs on translate test image");
        require(liveText->textLayout().blocks.size() >= 3,
                "expected >= 3 visual blocks in multi-column test image, got " + std::to_string(liveText->textLayout().blocks.size()));

        // Verify bottom-right collapsible mode bar starts COLLAPSED as a compact symbol
        auto* modeBar = liveText->findChild<QFrame*>(QStringLiteral("liveTextModeBar"));
        auto* modeToggleBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextModeToggle"));
        auto* modeOrigBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextModeOriginal"));
        auto* modeTrBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextModeTranslated"));
        auto* modeCopyAllBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextCopyAllTranslation"));
        require(modeBar != nullptr && modeBar->isVisible(), "liveTextModeBar not visible after OCR");
        require(modeToggleBtn != nullptr && modeToggleBtn->isVisible(), "liveTextModeToggle symbol button missing/hidden");
        require(modeToggleBtn->toolTip() == hyprcapture::ui::uiText("Translation settings"),
                "liveTextModeToggle tooltip not localized: " + modeToggleBtn->toolTip().toStdString());
        require(!liveText->isModeBarExpanded(), "liveTextModeBar should start collapsed by default");
        require(modeBar->width() <= 54 && modeBar->height() <= 54,
                "collapsed liveTextModeBar too large: " + std::to_string(modeBar->width()) + "x" + std::to_string(modeBar->height()));
        require(modeOrigBtn != nullptr && !modeOrigBtn->isVisible(), "modeOrigBtn should be hidden while collapsed");
        require(modeTrBtn != nullptr && !modeTrBtn->isVisible(), "modeTrBtn should be hidden while collapsed");
        require(modeOrigBtn->text() == hyprcapture::ui::uiText("Original"), "Original button not localized");
        require(modeTrBtn->text() == hyprcapture::ui::uiText("Translated"), "Translated button not localized");
        {
            const QRect mbInEd(liveText->mapTo(&editor, modeBar->geometry().topLeft()), modeBar->size());
            require(!mbInEd.intersects(editor.toolbarGeometry()),
                    "collapsed modeBar overlapped editor toolbarGeometry!");
        }

        // Workflow A: Select English sentence in the hero header ("Private local neural translation runs completely offline on your computer.")
        const auto& layout = liveText->textLayout();
        const QRectF rPrivate = findWordImageRect(layout, QStringLiteral("Private"));
        const QRectF rComputer = findWordImageRect(layout, QStringLiteral("computer"));
        require(!rPrivate.isEmpty() && !rComputer.isEmpty(),
                "OCR words 'Private'/'computer' not found in layout: " + layout.text.toStdString());

        const QPointF sPt = imgToLayer(editor, liveText, trImg.size(), QPointF(rPrivate.left() + 2.0, rPrivate.center().y()));
        const QPointF ePt = imgToLayer(editor, liveText, trImg.size(), QPointF(rComputer.right() - 2.0, rComputer.center().y()));
        QMouseEvent pEv(QEvent::MouseButtonPress, sPt, QPointF(liveText->mapToGlobal(sPt.toPoint())), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent mEv(QEvent::MouseMove, ePt, QPointF(liveText->mapToGlobal(ePt.toPoint())), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent rEv(QEvent::MouseButtonRelease, ePt, QPointF(liveText->mapToGlobal(ePt.toPoint())), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &pEv);
        QCoreApplication::sendEvent(liveText, &mEv);
        QCoreApplication::sendEvent(liveText, &rEv);
        processFor(120);

        const QString selEng = liveText->selectedText().trimmed();
        require(selEng.contains(QStringLiteral("Private")) && selEng.contains(QStringLiteral("offline")),
                "unexpected selection for Workflow A: '" + selEng.toStdString() + "'");

        auto* translateSelBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextTranslateSelection"));
        require(translateSelBtn != nullptr && translateSelBtn->isVisible(), "liveTextTranslateSelection button missing/hidden");
        require(translateSelBtn->text() == hyprcapture::ui::uiText("Translate"), "Translate button not localized to Turkish");

        int trReadyCount = 0;
        QObject::connect(liveText, &hyprcapture::ui::LiveTextLayer::translationReady, [&] { ++trReadyCount; });

        // Click 'Çevir' -> wait for real offline NLLB-200 translation!
        const int beforeCount = trReadyCount;
        translateSelBtn->click();
        for (int i = 0; i < 300 && trReadyCount == beforeCount; ++i)
            processFor(50);
        require(trReadyCount > beforeCount, "Workflow A selection translation did not emit translationReady");
        processFor(100);

        auto* card = liveText->findChild<QFrame*>(QStringLiteral("liveTextTranslateCard"));
        auto* srcCombo = liveText->findChild<QComboBox*>(QStringLiteral("liveTextTranslateSource"));
        auto* tgtCombo = liveText->findChild<QComboBox*>(QStringLiteral("liveTextTranslateTarget"));
        auto* swapBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextTranslateSwap"));
        auto* badge = liveText->findChild<QLabel*>(QStringLiteral("liveTextTranslateBadge"));
        auto* outputEdit = liveText->findChild<QTextEdit*>(QStringLiteral("liveTextTranslateOutput"));
        auto* copyTrBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextCopyTranslation"));
        auto* trImgBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextTranslateImageFromCard"));

        require(card != nullptr && card->isVisible() && editor.isTranslateCardVisible(), "liveTextTranslateCard not visible");
        require(srcCombo != nullptr && srcCombo->currentText().contains(hyprcapture::ui::uiText("English")),
                "source combo missing detected English: " + srcCombo->currentText().toStdString());
        require(tgtCombo != nullptr && tgtCombo->currentText().contains(hyprcapture::ui::uiText("Turkish")),
                "target combo missing resolved Turkish: " + tgtCombo->currentText().toStdString());
        require(badge != nullptr && badge->text() == hyprcapture::ui::uiText("Cloud · Google"),
                "unexpected initial auto engine badge (expected Bulut · Google): " + badge->text().toStdString());
        require(outputEdit != nullptr && outputEdit->isVisible() && outputEdit->isReadOnly(), "translate output QTextEdit invalid");
        const QString translatedCardText = outputEdit->toPlainText().trimmed();
        require(translatedCardText.size() >= 15, "translated card text unexpectedly short: " + translatedCardText.toStdString());
        require(copyTrBtn != nullptr && copyTrBtn->isEnabled() && copyTrBtn->text() == hyprcapture::ui::uiText("Copy translation"),
                "Copy translation button invalid");
        require(trImgBtn != nullptr && trImgBtn->isVisible() && trImgBtn->text() == hyprcapture::ui::uiText("Translate image"),
                "Translate image button invalid");

        // Capture full-window Visual QA Screenshot #1 (Selection Translation Card with Bulut · Google!)
        editor.repaint();
        processFor(80);
        const QPixmap cardGrab = editor.grab();
        require(!cardGrab.isNull() && cardGrab.save(cardShotOut, "PNG"),
                "failed to save selection card screenshot to " + cardShotOut.toStdString());
        std::cout << "[PASS] Workflow A Selection Card: src='" << srcCombo->currentText().toStdString()
                  << "' tgt='" << tgtCombo->currentText().toStdString()
                  << "' badge='" << badge->text().toStdString()
                  << "' out='" << translatedCardText.toStdString() << "'" << std::endl;

        // 1-click badge toggle: Cloud · Google -> Local · NLLB-200 -> Cloud · Google!
        auto clickBadge = [&]() {
            const QPointF bp(badge->width() * 0.5, badge->height() * 0.5);
            const QPointF bg(badge->mapToGlobal(bp.toPoint()));
            QMouseEvent bpEv(QEvent::MouseButtonPress, bp, bg, Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
            QMouseEvent brEv(QEvent::MouseButtonRelease, bp, bg, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
            QCoreApplication::sendEvent(badge, &bpEv);
            QCoreApplication::sendEvent(badge, &brEv);
        };
        {
            const int beforeToggleLocal = trReadyCount;
            clickBadge();
            for (int i = 0; i < 300 && trReadyCount == beforeToggleLocal; ++i)
                processFor(50);
            require(trReadyCount > beforeToggleLocal, "clicking badge did not re-translate via Local NLLB-200");
            processFor(60);
            require(badge->text() == hyprcapture::ui::uiText("Local · NLLB-200"),
                    "clicking badge did not switch to Local · NLLB-200: " + badge->text().toStdString());
            const QString localCardText = outputEdit->toPlainText().trimmed();
            require(localCardText.size() >= 15, "local NLLB card text unexpectedly short: " + localCardText.toStdString());

            const int beforeToggleGoogle = trReadyCount;
            clickBadge();
            for (int i = 0; i < 300 && trReadyCount == beforeToggleGoogle; ++i)
                processFor(50);
            require(trReadyCount > beforeToggleGoogle, "second badge click did not switch back to Google");
            processFor(60);
            require(badge->text() == hyprcapture::ui::uiText("Cloud · Google"),
                    "second badge click did not restore Cloud · Google: " + badge->text().toStdString());
            std::cout << "[PASS] 1-click liveTextTranslateBadge toggle verified: Cloud · Google <-> Local · NLLB-200 (local='"
                      << localCardText.toStdString() << "')" << std::endl;
        }

        // Verify 'Çeviriyi kopyala' persists to Wayland daemon clipboard
        clearDaemonClipboard();
        processFor(50);
        copyTrBtn->click();
        processFor(120);
        require(readDaemonClipboardText() == translatedCardText,
                "Copy translation clipboard mismatch: '" + readDaemonClipboardText().toStdString() + "'");

        // Verify selecting a single word inside read-only QTextEdit + Ctrl+C copies ONLY that word!
        outputEdit->setFocus();
        QTextCursor tc = outputEdit->textCursor();
        tc.movePosition(QTextCursor::Start);
        tc.movePosition(QTextCursor::EndOfWord, QTextCursor::KeepAnchor);
        outputEdit->setTextCursor(tc);
        const QString expectedWord = outputEdit->textCursor().selectedText().trimmed();
        require(!expectedWord.isEmpty() && expectedWord != translatedCardText, "could not select single word in translate QTextEdit");
        clearDaemonClipboard();
        processFor(150);
        // Verify ShortcutOverride is accepted for Copy on m_translateOutput so AnnotationEditor's QShortcut never hijacks it!
        QKeyEvent cardCopyOverride(QEvent::ShortcutOverride, Qt::Key_C, Qt::ControlModifier);
        QCoreApplication::sendEvent(outputEdit, &cardCopyOverride);
        require(cardCopyOverride.isAccepted(), "m_translateOutput did not accept ShortcutOverride for Copy");
        QKeyEvent cardCtrlC(QEvent::KeyPress, Qt::Key_C, Qt::ControlModifier);
        QCoreApplication::sendEvent(outputEdit, &cardCtrlC);
        processFor(150);
        const QString clipWord = readDaemonClipboardText().trimmed();
        require(clipWord == expectedWord,
                "QTextEdit single-word Ctrl+C copied wrong text: '" + clipWord.toStdString() + "' expected '" + expectedWord.toStdString() + "'");

        // Verify target language change to German re-translates live
        const int deuIdx = tgtCombo->findData(QStringLiteral("deu"));
        require(deuIdx >= 0, "deu not found in target combo");
        const int beforeDeu = trReadyCount;
        tgtCombo->setCurrentIndex(deuIdx);
        for (int i = 0; i < 300 && trReadyCount == beforeDeu; ++i)
            processFor(50);
        require(trReadyCount > beforeDeu, "changing target language to German did not re-translate");
        const QString germanOut = outputEdit->toPlainText().trimmed();
        require(!germanOut.isEmpty() && germanOut != translatedCardText, "German re-translation unchanged");

        // Verify Swap button swaps src<->tgt
        const int beforeSwap = trReadyCount;
        swapBtn->click();
        for (int i = 0; i < 300 && trReadyCount == beforeSwap; ++i)
            processFor(50);
        require(trReadyCount > beforeSwap, "Swap button did not trigger re-translation");
        require(srcCombo->currentData().toString() == QStringLiteral("deu") &&
                tgtCombo->currentData().toString() == QStringLiteral("eng"),
                "Swap did not swap deu <-> eng");

        // Reset source & target back to Auto before testing Esc & Workflow B
        srcCombo->setCurrentIndex(srcCombo->findData(QStringLiteral("auto")));
        tgtCombo->setCurrentIndex(tgtCombo->findData(QStringLiteral("auto")));
        processFor(50);

        // Esc once closes card while keeping Live Text & selection active!
        QKeyEvent escCard(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &escCard);
        processFor(80);
        require(!editor.isTranslateCardVisible() && editor.isLiveTextOn() && editor.hasLiveTextSelection(),
                "Esc did not close translate card while preserving Live Text selection");

        // T shortcut re-opens card on selection, Esc closes again
        QKeyEvent keyT(QEvent::KeyPress, Qt::Key_T, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &keyT);
        processFor(80);
        require(editor.isTranslateCardVisible(), "T shortcut did not re-open translate card");
        QCoreApplication::sendEvent(liveText, &escCard);
        processFor(80);
        require(!editor.isTranslateCardVisible(), "second Esc did not close translate card");

        // === Part B: Workflow B (In-Place Image Translation Overlay) ===
        // Expand bottom-right translation symbol to click 'Çeviri'
        const QRect colRectInEd(liveText->mapTo(&editor, modeBar->geometry().topLeft()), modeBar->size());
        modeToggleBtn->click();
        processFor(80);
        require(liveText->isModeBarExpanded(), "clicking liveTextModeToggle did not expand mode bar");
        require(modeOrigBtn->isVisible() && modeTrBtn->isVisible(), "mode bar controls not visible after expand");
        {
            const QRect expRectInEd(liveText->mapTo(&editor, modeBar->geometry().topLeft()), modeBar->size());
            require(std::abs(expRectInEd.right() - colRectInEd.right()) <= 2,
                    "expanded modeBar right edge shifted! col=" + std::to_string(colRectInEd.right()) +
                        " exp=" + std::to_string(expRectInEd.right()));
            require(!expRectInEd.intersects(editor.toolbarGeometry()),
                    "expanded modeBar overlapped editor toolbarGeometry!");
        }

        const int beforeOverlay = trReadyCount;
        modeTrBtn->click();
        for (int i = 0; i < 400 && (trReadyCount == beforeOverlay || !editor.isTranslatedOverlayActive()); ++i)
            processFor(50);
        require(editor.isTranslatedOverlayActive() && trReadyCount > beforeOverlay,
                "Workflow B in-place translated overlay did not activate");
        processFor(100);

        require(modeTrBtn->isChecked() && !modeOrigBtn->isChecked(), "mode bar toggle state wrong in Translated view");
        require(modeCopyAllBtn != nullptr && modeCopyAllBtn->isVisible(), "Copy all translation button not visible in Translated view");
        const auto& trLayout = liveText->textLayout();
        require(!trLayout.runs.empty() && trLayout.text != layout.text, "translated overlay layout not active");

        // Pick a translated run inside the Left Light Card (y in [220, 420], x < 560) and drag-select across it!
        int chosenRunIdx = -1;
        for (int i = 0; i < static_cast<int>(trLayout.runs.size()); ++i) {
            const QRectF br = trLayout.runs[static_cast<std::size_t>(i)].area.boundingRect();
            const QString rt = trLayout.text.mid(trLayout.runs[static_cast<std::size_t>(i)].begin,
                                                 trLayout.runs[static_cast<std::size_t>(i)].end - trLayout.runs[static_cast<std::size_t>(i)].begin).trimmed();
            if (br.top() >= 250.0 && br.bottom() <= 435.0 && br.left() < 540.0 && rt.size() >= 10) {
                chosenRunIdx = i;
                break;
            }
        }
        if (chosenRunIdx < 0) chosenRunIdx = 0;
        const QRectF trRunRect = trLayout.runs[static_cast<std::size_t>(chosenRunIdx)].area.boundingRect();

        // Hover over translated text -> verify IBeam cursor!
        const QPointF trHoverPt = imgToLayer(editor, liveText, trImg.size(), trRunRect.center());
        QMouseEvent trHover(QEvent::MouseMove, trHoverPt, QPointF(liveText->mapToGlobal(trHoverPt.toPoint())),
                            Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &trHover);
        processFor(40);
        require(liveText->cursor().shape() == Qt::IBeamCursor, "expected Qt::IBeamCursor over translated overlay text");

        // Drag-select clean whole translated Turkish words right on top of the image!
        const QPointF trDragStart = imgToLayer(editor, liveText, trImg.size(), QPointF(trRunRect.left() + 0.5, trRunRect.center().y()));
        const QPointF trDragEnd = imgToLayer(editor, liveText, trImg.size(), QPointF(trRunRect.right() - 0.5, trRunRect.center().y()));
        QMouseEvent tp(QEvent::MouseButtonPress, trDragStart, QPointF(liveText->mapToGlobal(trDragStart.toPoint())), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent tm(QEvent::MouseMove, trDragEnd, QPointF(liveText->mapToGlobal(trDragEnd.toPoint())), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent tr(QEvent::MouseButtonRelease, trDragEnd, QPointF(liveText->mapToGlobal(trDragEnd.toPoint())), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &tp);
        QCoreApplication::sendEvent(liveText, &tm);
        QCoreApplication::sendEvent(liveText, &tr);
        processFor(120);

        const QString selTranslated = liveText->selectedText().trimmed();
        require(selTranslated.size() >= 3, "failed to select translated text on overlay: '" + selTranslated.toStdString() + "'");

        // Capture full-window Visual QA Screenshot #2 (In-Place Translated Overlay + Active Selection!)
        {
            const QRect mbInEd(liveText->mapTo(&editor, modeBar->geometry().topLeft()), modeBar->size());
            require(!mbInEd.intersects(editor.toolbarGeometry()),
                    "translated modeBar overlapped editor toolbarGeometry!");
        }
        editor.repaint();
        processFor(80);
        const QPixmap overlayGrab = editor.grab();
        require(!overlayGrab.isNull() && overlayGrab.save(overlayShotOut, "PNG"),
                "failed to save translated overlay screenshot to " + overlayShotOut.toStdString());
        std::cout << "[PASS] Workflow B Translated Overlay: blocks=" << layout.blocks.size()
                  << " translatedRuns=" << trLayout.runs.size()
                  << " selectedTranslated='" << selTranslated.toStdString() << "'" << std::endl;

        // Ctrl+C on translated overlay selection -> persistent Wayland clipboard gets selected translated text!
        clearDaemonClipboard();
        processFor(50);
        QKeyEvent ovTrCtrlC(QEvent::KeyPress, Qt::Key_C, Qt::ControlModifier);
        QCoreApplication::sendEvent(liveText, &ovTrCtrlC);
        processFor(120);
        require(readDaemonClipboardText().trimmed() == selTranslated,
                "Ctrl+C on translated overlay copied wrong text: '" + readDaemonClipboardText().toStdString() + "'");

        // Click 'Copy all translation' button -> copies full multi-block Turkish translation!
        if (!liveText->isModeBarExpanded()) {
            modeToggleBtn->click();
            processFor(60);
        }
        clearDaemonClipboard();
        processFor(50);
        modeCopyAllBtn->click();
        processFor(120);
        const QString allTrClip = readDaemonClipboardText().trimmed();
        require(allTrClip.size() >= 60 && allTrClip.contains(QStringLiteral("\n\n")),
                "Copy all translation did not copy full multi-block Turkish translation: '" + allTrClip.toStdString() + "'");

        // Non-destructive export compositing: resultImage() includes translated plates while active,
        // and returns exact unmodified base when switched back to Original!
        const QImage exportedTr = editor.resultImage();
        const int trExportDiff = countDiffPixels(trImg, exportedTr);
        require(trExportDiff > 5000,
                "resultImage() while Translated overlay active did not composite plates (diff=" + std::to_string(trExportDiff) + ")");

        if (!liveText->isModeBarExpanded()) {
            modeToggleBtn->click();
            processFor(60);
        }
        modeOrigBtn->click();
        processFor(60);
        require(!editor.isTranslatedOverlayActive(), "Original button did not turn off Translated overlay");
        require(countDiffPixels(trImg, editor.resultImage()) == 0,
                "switching back to Original left residue in resultImage()!");

        // Instant cache toggle back to Translated (< 300 ms)
        QElapsedTimer cacheTimer;
        cacheTimer.start();
        modeTrBtn->click();
        processFor(40);
        const qint64 cacheMs = cacheTimer.elapsed();
        require(editor.isTranslatedOverlayActive() && cacheMs < 300,
                "cached toggle back to Translated was slow or failed (ms=" + std::to_string(cacheMs) + ")");

        // 1-click Google <-> Yerel engine toggle in expanded bottom-right modeBar (zero stale cross-engine cache!)
        {
            if (!liveText->isModeBarExpanded()) {
                modeToggleBtn->click();
                processFor(60);
            }
            auto* modeEngineBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextModeEngine"));
            require(modeEngineBtn != nullptr && modeEngineBtn->isVisible(), "liveTextModeEngine missing/hidden in expanded modeBar");
            require(modeEngineBtn->text() == QStringLiteral("Google"),
                    "expected modeEngineBtn='Google', got: " + modeEngineBtn->text().toStdString());
            const int beforeEngLocal = trReadyCount;
            modeEngineBtn->click();
            for (int i = 0; i < 400 && trReadyCount == beforeEngLocal; ++i)
                processFor(50);
            require(trReadyCount > beforeEngLocal && editor.isTranslatedOverlayActive(),
                    "clicking liveTextModeEngine did not immediately re-translate overlay locally");
            processFor(60);
            require(modeEngineBtn->text() == hyprcapture::ui::uiText("Local"),
                    "modeEngineBtn did not flip to localized 'Local': " + modeEngineBtn->text().toStdString());
            const QRect engExpInEd(liveText->mapTo(&editor, modeBar->geometry().topLeft()), modeBar->size());
            require(!engExpInEd.intersects(editor.toolbarGeometry()), "expanded modeBar w/ Yerel button overlapped toolbar");

            const int beforeEngGoogle = trReadyCount;
            modeEngineBtn->click();
            for (int i = 0; i < 400 && trReadyCount == beforeEngGoogle; ++i)
                processFor(50);
            require(trReadyCount > beforeEngGoogle && editor.isTranslatedOverlayActive(),
                    "clicking liveTextModeEngine again did not switch back to Google");
            processFor(60);
            require(modeEngineBtn->text() == QStringLiteral("Google"),
                    "modeEngineBtn did not flip back to 'Google': " + modeEngineBtn->text().toStdString());
            std::cout << "[PASS] 1-click liveTextModeEngine overlay toggle verified: Google <-> "
                      << hyprcapture::ui::uiText("Local").toStdString() << " (immediate re-translate, 0 overlap)" << std::endl;
        }

        // Shift+T shortcut toggles Translated view off and back on
        QKeyEvent shiftT(QEvent::KeyPress, Qt::Key_T, Qt::ShiftModifier);
        QCoreApplication::sendEvent(liveText, &shiftT);
        processFor(60);
        require(!editor.isTranslatedOverlayActive(), "Shift+T did not toggle Translated view off");
        QCoreApplication::sendEvent(liveText, &shiftT);
        processFor(60);
        require(editor.isTranslatedOverlayActive(), "second Shift+T did not toggle Translated view back on");

        // === Part C: Missing-Model Inline Prompt (zero silent network downloads!) ===
        hyprcapture::TranslateConfig missingCfg = trCfg;
        missingCfg.engine = "ctranslate2";
        missingCfg.modelDir = emptyModelDir.toStdString();
        editor.setTranslateConfig(missingCfg);
        processFor(60);
        liveText->selectAll();
        processFor(40);
        liveText->translateSelection();
        for (int i = 0; i < 60; ++i) {
            auto* panel = liveText->findChild<QWidget*>(QStringLiteral("liveTextInstallPanel"));
            if (panel && panel->isVisible()) break;
            processFor(50);
        }
        auto* installPanel = liveText->findChild<QWidget*>(QStringLiteral("liveTextInstallPanel"));
        auto* installPrompt = liveText->findChild<QLabel*>(QStringLiteral("liveTextInstallPrompt"));
        auto* downloadBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextDownloadModel"));
        require(installPanel != nullptr && installPanel->isVisible(), "missing-model install panel not shown");
        require(installPrompt != nullptr && installPrompt->text().contains(QStringLiteral("SHA-256")) &&
                installPrompt->text().contains(QStringLiteral("MB")),
                "missing-model prompt missing SHA-256/MB info: " + installPrompt->text().toStdString());
        require(downloadBtn != nullptr && downloadBtn->isVisible() && downloadBtn->isEnabled() &&
                downloadBtn->text() == hyprcapture::ui::uiText("Download local model"),
                "Download local model button invalid: " + downloadBtn->text().toStdString());
        require(QDir(emptyModelDir).entryList(QDir::NoDotAndDotDot | QDir::AllEntries).isEmpty(),
                "silent download occurred in emptyModelDir!");
        std::cout << "[PASS] Missing-model inline prompt verified (zero silent downloads, prompt='"
                  << installPrompt->text().toStdString() << "')" << std::endl;

        editor.hide();
        processFor(60);
    }

    // === Part D: CaptureOverlay with --ocr-translate (`ocrTranslate = true`) ===
    {
        QFile sf(overlaySessionPath);
        require(sf.open(QIODevice::ReadOnly), "failed to open translate overlay session json");
        const QString sessionJson = QString::fromUtf8(sf.readAll());
        sf.close();

        hyprcapture::CaptureDefaults defaults;
        defaults.mode = hyprcapture::CaptureMode::Region;
        defaults.save = false;
        defaults.clipboard = true;
        defaults.showThumbnail = false;
        defaults.screenshotNotification = false;
        defaults.inPlaceEditToolbar = true;
        defaults.ocr = ocrCfg;
        defaults.translate = trCfg;

        CaptureOverlay overlay(defaults, false, false, false, sessionJson, nullptr, nullptr, false, true, true);
        overlay.show();
        overlay.raise();
        overlay.activateWindow();
        processFor(150);

        QPushButton* trToggle = nullptr;
        for (auto* btn : overlay.findChildren<QPushButton*>(QStringLiteral("captureActionButton"))) {
            if (btn->property("captureAction").toString() == QLatin1String("translate")) {
                trToggle = btn;
                break;
            }
        }
        require(trToggle != nullptr && trToggle->isVisible() && trToggle->isCheckable() && trToggle->isChecked(),
                "CaptureOverlay Translate (T) toggle missing or not checked when ocrTranslate=true");

        const QPoint p1(20, 20);
        const QPoint p2(1140, 640);
        QMouseEvent press(QEvent::MouseButtonPress, QPointF(p1), QPointF(overlay.mapToGlobal(p1)), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent move(QEvent::MouseMove, QPointF(p2), QPointF(overlay.mapToGlobal(p2)), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent release(QEvent::MouseButtonRelease, QPointF(p2), QPointF(overlay.mapToGlobal(p2)), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(&overlay, &press);
        QCoreApplication::sendEvent(&overlay, &move);
        QCoreApplication::sendEvent(&overlay, &release);
        processFor(200);

        require(overlay.isVisible() && overlay.isEditing(), "CaptureOverlay --ocr-translate did not open in-place editor");
        auto* ed = overlay.findChild<AnnotationEditor*>(QStringLiteral("inPlaceEditor"));
        require(ed != nullptr && ed->isVisible(), "CaptureOverlay inPlaceEditor missing");
        for (int i = 0; i < 400 && !ed->isTranslatedOverlayActive(); ++i)
            processFor(50);
        require(ed->isTranslatedOverlayActive(), "CaptureOverlay --ocr-translate did not auto-activate translated overlay");

        overlay.hide();
        processFor(60);
        std::cout << "[PASS] CaptureOverlay --ocr-translate (T toggle -> region drag -> auto full-image Turkish overlay) verified" << std::endl;
    }

    hyprcapture::releaseTranslateCache();
    return 0;
}

int cmdModeBarQa(int argc, char** argv) {
    qputenv("QT_WAYLAND_SHELL_INTEGRATION", "layer-shell");
    qputenv("HYPRCAPTURE_REDUCED_MOTION", "1");
    qputenv("LANG", "tr_TR.UTF-8");
    qputenv("LC_ALL", "tr_TR.UTF-8");
    qunsetenv("HYPRCAPTURE_LANGUAGE");
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("plasmacapture-qa"));
    app.setQuitOnLastWindowClosed(false);
    require(argc >= 5, "usage: --modebar-qa <collapsed_aligned_png> <expanded_bottomright_png> <fullscreen_expanded_png>");
    const QString collapsedShotOut = QString::fromUtf8(argv[2]);
    const QString expandedShotOut = QString::fromUtf8(argv[3]);
    const QString fullscreenShotOut = QString::fromUtf8(argv[4]);

    require(hyprcapture::ui::installUiTranslations(QStringLiteral("tr")) == QStringLiteral("tr"),
            "installUiTranslations('tr') failed");

    const auto detected = hyprcapture::plasma::detectOcrDefaults();
    hyprcapture::OcrConfig ocrCfg;
    ocrCfg.mode = "both";
    ocrCfg.engine = detected.engine;
    ocrCfg.languages = detected.languages;
    ocrCfg.timeout = 30;

    hyprcapture::TranslateConfig trCfg;
    trCfg.mode = "on";
    trCfg.engine = "auto";
    trCfg.sourceLanguage = "auto";
    trCfg.targetLanguage = "auto";
    trCfg.model = "nllb-600m";
    trCfg.timeout = 30;

    auto assertBottomRightBar = [](AnnotationEditor& editor, hyprcapture::ui::LiveTextLayer* liveText,
                                   bool expectExpanded, const char* label) -> QRect {
        auto* modeBar = liveText->findChild<QFrame*>(QStringLiteral("liveTextModeBar"));
        auto* toggleBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextModeToggle"));
        auto* origBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextModeOriginal"));
        auto* trBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextModeTranslated"));
        auto* engineBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextModeEngine"));
        auto* targetCombo = liveText->findChild<QComboBox*>(QStringLiteral("liveTextModeTarget"));
        require(modeBar != nullptr && modeBar->isVisible(), std::string(label) + ": liveTextModeBar not visible");
        require(toggleBtn != nullptr && toggleBtn->isVisible(), std::string(label) + ": liveTextModeToggle not visible");
        require(liveText->isModeBarExpanded() == expectExpanded,
                std::string(label) + ": unexpected isModeBarExpanded state");
        const QRect mbInEd(liveText->mapTo(&editor, modeBar->geometry().topLeft()), modeBar->size());
        const QRect tbRect = editor.toolbarGeometry();
        require(editor.rect().contains(mbInEd), std::string(label) + ": modeBar escaped editor bounds");
        require(!mbInEd.intersects(tbRect),
                std::string(label) + ": modeBar intersects editor toolbar! mb=(" +
                    std::to_string(mbInEd.x()) + "," + std::to_string(mbInEd.y()) + " " +
                    std::to_string(mbInEd.width()) + "x" + std::to_string(mbInEd.height()) + ") tb=(" +
                    std::to_string(tbRect.x()) + "," + std::to_string(tbRect.y()) + " " +
                    std::to_string(tbRect.width()) + "x" + std::to_string(tbRect.height()) + ")");
        // Must stay anchored on the right side (bottom-right corner or right-aligned above toolbar)
        require(editor.rect().right() - mbInEd.right() <= 24,
                std::string(label) + ": modeBar not anchored to right edge! right=" + std::to_string(mbInEd.right()) +
                    " edRight=" + std::to_string(editor.rect().right()));
        if (!expectExpanded) {
            require(mbInEd.width() <= 54 && mbInEd.height() <= 54,
                    std::string(label) + ": collapsed symbol bar too large: " + std::to_string(mbInEd.width()) + "x" + std::to_string(mbInEd.height()));
            require(origBtn != nullptr && !origBtn->isVisible(), std::string(label) + ": origBtn visible when collapsed");
            require(trBtn != nullptr && !trBtn->isVisible(), std::string(label) + ": trBtn visible when collapsed");
            require(engineBtn != nullptr && !engineBtn->isVisible(), std::string(label) + ": engineBtn visible when collapsed");
        } else {
            require(mbInEd.width() >= 260, std::string(label) + ": expanded bar too narrow: " + std::to_string(mbInEd.width()));
            require(origBtn != nullptr && origBtn->isVisible(), std::string(label) + ": origBtn hidden when expanded");
            require(trBtn != nullptr && trBtn->isVisible(), std::string(label) + ": trBtn hidden when expanded");
            require(engineBtn != nullptr && engineBtn->isVisible(), std::string(label) + ": engineBtn hidden when expanded");
            require(targetCombo != nullptr && targetCombo->isVisible() && targetCombo->width() >= 110,
                    std::string(label) + ": targetCombo hidden or clipped");
        }
        std::cout << "[PASS] " << label << ": modeBar=(" << mbInEd.x() << "," << mbInEd.y() << " "
                  << mbInEd.width() << "x" << mbInEd.height() << ") tb=(" << tbRect.x() << "," << tbRect.y()
                  << " " << tbRect.width() << "x" << tbRect.height() << ") -> 0 overlap!" << std::endl;
        return mbInEd;
    };

    // === Scenario A: Size-aligned Turkish typography + Collapsed/Expanded Bottom-Right Symbol ===
    {
        const QImage trImg = makeTranslateTestImage();
        AnnotationEditor editor;
        editor.resize(1320, 780);
        editor.setImage(trImg);
        editor.setOcrConfig(ocrCfg, hyprcapture::NotificationBackend::System, true);
        editor.setTranslateConfig(trCfg);
        editor.show();
        processFor(160);

        // First recognize original OCR layout to record original line heights for quantitative alignment checks
        editor.activateLiveText();
        auto* liveText = editor.findChild<hyprcapture::ui::LiveTextLayer*>(QStringLiteral("liveTextLayer"));
        require(liveText != nullptr, "liveTextLayer missing");
        for (int i = 0; i < 200 && (liveText->busy() || liveText->textLayout().runs.empty()); ++i)
            processFor(50);
        require(!liveText->busy() && !liveText->textLayout().blocks.empty(), "OCR blocks empty");
        const auto origBlocks = liveText->textLayout().blocks;
        double origHeroH = 0.0;
        double origCardHeadingH = 0.0;
        double origCardBodyH = 0.0;
        for (const auto& b : origBlocks) {
            require(!b.tightUnionRect.isEmpty(), "Block::tightUnionRect empty");
            if (b.rect.top() < 110.0 && b.avgLineHeight > origHeroH)
                origHeroH = b.avgLineHeight;
            else if (b.rect.top() >= 210.0 && b.rect.top() <= 275.0 && b.rect.left() < 500.0)
                origCardHeadingH = std::max(origCardHeadingH, b.avgLineHeight);
            else if (b.rect.top() >= 270.0 && b.rect.bottom() <= 430.0 && b.rect.left() < 500.0)
                origCardBodyH = std::max(origCardBodyH, b.avgLineHeight);
        }
        require(origHeroH >= 20.0 && origCardHeadingH >= 14.0 && origCardBodyH >= 10.0,
                "failed to measure original OCR line heights");

        // Trigger full-image Turkish translation (modeBar stays COLLAPSED by default!)
        liveText->translateImage();
        for (int i = 0; i < 400 && !editor.isTranslatedOverlayActive(); ++i)
            processFor(50);
        require(editor.isTranslatedOverlayActive(), "Scenario A translated overlay did not activate");
        processFor(120);

        // Verify typography alignment & #75 cross-block tier + column axis consistency quantitatively!
        double trHeroH = 0.0;
        double trCardHeadingH = 0.0;
        double trRightHeadingH = 0.0;
        double trBottomHeadingH = 0.0;
        double trCardBodyH = 0.0;
        double trRightBodyH = 0.0;
        double trBottomBodyH = 0.0;
        std::vector<double> heroLefts;
        std::vector<double> leftColLefts;
        std::vector<double> rightColLefts;
        for (const auto& run : liveText->textLayout().runs) {
            const QRectF r = run.area.boundingRect();
            if (r.top() < 115.0) {
                trHeroH = std::max(trHeroH, r.height());
                heroLefts.push_back(r.left());
            } else if (r.top() >= 115.0 && r.bottom() <= 190.0) {
                heroLefts.push_back(r.left());
            } else if (r.top() >= 210.0 && r.top() <= 275.0 && r.left() < 500.0) {
                trCardHeadingH = std::max(trCardHeadingH, r.height());
                leftColLefts.push_back(r.left());
            } else if (r.top() >= 210.0 && r.top() <= 275.0 && r.left() > 550.0) {
                trRightHeadingH = std::max(trRightHeadingH, r.height());
                rightColLefts.push_back(r.left());
            } else if (r.top() >= 270.0 && r.bottom() <= 435.0 && r.left() < 500.0) {
                trCardBodyH = std::max(trCardBodyH, r.height());
                leftColLefts.push_back(r.left());
            } else if (r.top() >= 270.0 && r.bottom() <= 435.0 && r.left() > 550.0) {
                trRightBodyH = std::max(trRightBodyH, r.height());
                rightColLefts.push_back(r.left());
            } else if (r.top() >= 460.0 && r.top() <= 520.0 && r.left() < 500.0) {
                trBottomHeadingH = std::max(trBottomHeadingH, r.height());
                leftColLefts.push_back(r.left());
            } else if (r.top() >= 520.0 && r.bottom() <= 635.0 && r.left() < 500.0) {
                trBottomBodyH = std::max(trBottomBodyH, r.height());
                leftColLefts.push_back(r.left());
            }
        }
        // Note: orig OCR height is tight ink height (capHeight ~0.72*px for no-descender lines),
        // while translated synthetic run height is full QFontMetricsF::lineSpacing() (~1.42*px),
        // so identical visual font sizes yield tr/orig ratio ~1.1..2.1 depending on descenders.
        require(trHeroH >= origHeroH * 0.90 && trHeroH <= origHeroH * 2.30,
                "Hero translated height misaligned: orig=" + std::to_string(origHeroH) + " tr=" + std::to_string(trHeroH));
        require(trCardHeadingH >= origCardHeadingH * 0.90 && trCardHeadingH <= origCardHeadingH * 2.30,
                "Card heading translated height misaligned: orig=" + std::to_string(origCardHeadingH) + " tr=" + std::to_string(trCardHeadingH));
        require(trCardBodyH >= origCardBodyH * 0.90 && trCardBodyH <= origCardBodyH * 2.30,
                "Card body translated height misaligned: orig=" + std::to_string(origCardBodyH) + " tr=" + std::to_string(trCardBodyH));
        require(trHeroH > trCardHeadingH && trCardHeadingH > trCardBodyH,
                "Visual typography hierarchy lost: hero=" + std::to_string(trHeroH) +
                    " heading=" + std::to_string(trCardHeadingH) + " body=" + std::to_string(trCardBodyH));
        // Cross-block typographic tier consistency across sibling headings and bodies!
        require(trRightHeadingH > 0.0 && std::abs(trCardHeadingH - trRightHeadingH) <= 2.5,
                "Sibling card headings inconsistent: left=" + std::to_string(trCardHeadingH) + " right=" + std::to_string(trRightHeadingH));
        require(trBottomHeadingH > 0.0 && std::abs(trCardHeadingH - trBottomHeadingH) <= 2.5,
                "Bottom card heading inconsistent with top cards: top=" + std::to_string(trCardHeadingH) + " bottom=" + std::to_string(trBottomHeadingH));
        require(trRightBodyH > 0.0 && std::abs(trCardBodyH - trRightBodyH) <= 2.5,
                "Sibling card bodies inconsistent: left=" + std::to_string(trCardBodyH) + " right=" + std::to_string(trRightBodyH));
        require(trBottomBodyH > 0.0 && std::abs(trCardBodyH - trBottomBodyH) <= 2.5,
                "Bottom card body inconsistent with top cards: top=" + std::to_string(trCardBodyH) + " bottom=" + std::to_string(trBottomBodyH));
        auto spreadOf = [](const std::vector<double>& v) -> double {
            if (v.size() < 2) return 0.0;
            const auto [mn, mx] = std::minmax_element(v.begin(), v.end());
            return *mx - *mn;
        };
        require(heroLefts.size() >= 2 && spreadOf(heroLefts) <= 5.0,
                "Hero column left margin drifted: spread=" + std::to_string(spreadOf(heroLefts)));
        require(leftColLefts.size() >= 4 && spreadOf(leftColLefts) <= 5.0,
                "Left column card axis drifted: spread=" + std::to_string(spreadOf(leftColLefts)));
        require(rightColLefts.size() >= 2 && spreadOf(rightColLefts) <= 5.0,
                "Right column card axis drifted: spread=" + std::to_string(spreadOf(rightColLefts)));
        std::cout << "[PASS] Typography & column alignment verified: hero(" << origHeroH << "->" << trHeroH
                  << "), headings(" << trCardHeadingH << "/" << trRightHeadingH << "/" << trBottomHeadingH
                  << "), bodies(" << trCardBodyH << "/" << trRightBodyH << "/" << trBottomBodyH
                  << "), colSpread(hero=" << spreadOf(heroLefts) << "px, L=" << spreadOf(leftColLefts)
                  << "px, R=" << spreadOf(rightColLefts) << "px)" << std::endl;

        // 1. Collapsed state check + Screenshot #1 (Collapsed bottom-right symbol + size-aligned Turkish overlay!)
        const QRect colRect = assertBottomRightBar(editor, liveText, false, "Scenario A (collapsed-bottom-right)");
        editor.repaint();
        processFor(60);
        require(editor.grab().save(collapsedShotOut, "PNG"), "failed to save collapsed aligned screenshot");

        // 2. Click bottom-right symbol -> expands leftward preserving exact right edge + Screenshot #2!
        auto* toggleBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextModeToggle"));
        toggleBtn->click();
        processFor(80);
        const QRect expRect = assertBottomRightBar(editor, liveText, true, "Scenario A (expanded-bottom-right)");
        require(std::abs(expRect.right() - colRect.right()) <= 2,
                "right edge jumped on expand: col=" + std::to_string(colRect.right()) + " exp=" + std::to_string(expRect.right()));
        require(std::abs(expRect.bottom() - colRect.bottom()) <= 4,
                "vertical anchor jumped on expand: colBottom=" + std::to_string(colRect.bottom()) + " expBottom=" + std::to_string(expRect.bottom()));
        editor.repaint();
        processFor(60);
        require(editor.grab().save(expandedShotOut, "PNG"), "failed to save expanded bottom-right screenshot");

        // 3. Esc collapses expanded bar while preserving Live Text & Translated overlay!
        QKeyEvent escEv(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &escEv);
        processFor(80);
        assertBottomRightBar(editor, liveText, false, "Scenario A (Esc-collapse)");
        require(editor.isLiveTextOn() && editor.isTranslatedOverlayActive(),
                "Esc while mode bar expanded should only collapse bar, not exit Live Text/Translated view!");

        // 4. Re-expand, then click empty canvas margin -> collapses expanded bar cleanly!
        toggleBtn->click();
        processFor(60);
        require(liveText->isModeBarExpanded(), "re-expand failed");
        const QPointF emptyPt(16.0, 16.0);
        QMouseEvent cp(QEvent::MouseButtonPress, emptyPt, QPointF(liveText->mapToGlobal(emptyPt.toPoint())),
                       Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent cr(QEvent::MouseButtonRelease, emptyPt, QPointF(liveText->mapToGlobal(emptyPt.toPoint())),
                       Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &cp);
        QCoreApplication::sendEvent(liveText, &cr);
        processFor(80);
        assertBottomRightBar(editor, liveText, false, "Scenario A (canvas-click-collapse)");

        // 5. Re-expand, click symbol again -> collapses back to exact same right edge; turnOff resets expanded state!
        toggleBtn->click();
        processFor(60);
        require(liveText->isModeBarExpanded(), "second re-expand failed");
        toggleBtn->click();
        processFor(60);
        const QRect reColRect = assertBottomRightBar(editor, liveText, false, "Scenario A (toggle-recollapse)");
        require(std::abs(reColRect.right() - colRect.right()) <= 2, "right edge drifted after re-collapse");

        toggleBtn->click();
        processFor(50);
        require(liveText->isModeBarExpanded(), "expand before turnOff failed");
        liveText->turnOff(true);
        processFor(60);
        require(!liveText->isModeBarExpanded(), "turnOff did not reset m_modeBarExpanded");

        editor.hide();
        processFor(60);
    }

    // === Scenario B: True edge-to-edge fullscreen capture with top-center headline + bottom-right expand ===
    {
        AnnotationEditor editor;
        editor.resize(1280, 760);
        editor.show();
        processFor(180);
        const QImage fsImg = makeFullscreenTopTextImage(editor.size());
        editor.setImage(fsImg);
        editor.setImageDisplayRect(editor.rect());
        editor.setOcrConfig(ocrCfg, hyprcapture::NotificationBackend::System, true);
        editor.setTranslateConfig(trCfg);
        processFor(120);

        editor.activateLiveTextTranslate();
        auto* liveText = editor.findChild<hyprcapture::ui::LiveTextLayer*>(QStringLiteral("liveTextLayer"));
        require(liveText != nullptr, "fullscreen liveTextLayer missing");
        for (int i = 0; i < 400 && !editor.isTranslatedOverlayActive(); ++i)
            processFor(50);
        require(editor.isTranslatedOverlayActive(), "Scenario B fullscreen translated overlay did not activate");
        processFor(120);

        const QRect fsCol = assertBottomRightBar(editor, liveText, false, "Scenario B (fullscreen-collapsed)");
        auto* toggleBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextModeToggle"));
        toggleBtn->click();
        processFor(80);
        const QRect fsExp = assertBottomRightBar(editor, liveText, true, "Scenario B (fullscreen-expanded)");
        require(std::abs(fsExp.right() - fsCol.right()) <= 2, "fullscreen right edge jumped on expand");
        // Verify top-center headline (y < 90) is completely unobstructed!
        require(fsExp.top() > 120, "fullscreen modeBar placed near top-center headline!");

        editor.repaint();
        processFor(60);
        require(editor.grab().save(fullscreenShotOut, "PNG"), "failed to save fullscreen expanded screenshot");

        editor.hide();
        processFor(60);
    }

    hyprcapture::releaseTranslateCache();
    return 0;
}

int cmdScenePhotoQa(int argc, char** argv) {
    qputenv("QT_WAYLAND_SHELL_INTEGRATION", "layer-shell");
    qputenv("HYPRCAPTURE_REDUCED_MOTION", "1");
    qputenv("LANG", "tr_TR.UTF-8");
    qputenv("LC_ALL", "tr_TR.UTF-8");
    qunsetenv("HYPRCAPTURE_LANGUAGE");
    QApplication app(argc, argv);
    app.setApplicationName(QStringLiteral("plasmacapture-qa"));
    app.setQuitOnLastWindowClosed(false);
    require(argc >= 4, "usage: --scene-photo-qa <photo_selection_card_png> <photo_translated_overlay_png>");
    const QString selShotOut = QString::fromUtf8(argv[2]);
    const QString ovShotOut = QString::fromUtf8(argv[3]);

    require(hyprcapture::ui::installUiTranslations(QStringLiteral("tr")) == QStringLiteral("tr"),
            "installUiTranslations('tr') failed");

    const QImage enPhoto = makeBusyPhotoEnglishImage();
    const QImage trPhoto = makeBusyPhotoTurkishImage();
    const QString tmpBase = QDir::tempPath() + QStringLiteral("/pc-scene-qa-%1").arg(getpid());
    QDir().mkpath(tmpBase);
    const QString enPng = tmpBase + QStringLiteral("/busy_photo_en.png");
    const QString trPng = tmpBase + QStringLiteral("/busy_photo_tr.png");
    require(enPhoto.save(enPng, "PNG"), "save busy_photo_en.png");
    require(trPhoto.save(trPng, "PNG"), "save busy_photo_tr.png");

    hyprcapture::OcrConfig sceneCfg;
    sceneCfg.mode = "both";
    sceneCfg.engine = "auto"; // resolves to native PP-OCRv5 scene engine!
    sceneCfg.languages = "tur+eng";
    sceneCfg.timeout = 30;

    // 1. Direct C++ PP-OCRv5 Scene-Text OCR on busy English photo (incl. -6.5 deg tilted banner) + busy Turkish photo!
    QElapsedTimer tCold;
    tCold.start();
    const auto enResp = hyprcapture::runOcrEngine(enPng.toStdString(), sceneCfg);
    const qint64 coldMs = tCold.elapsed();
    require(static_cast<bool>(enResp), "scene OCR on busy English photo failed: " + enResp.error);
    const std::string enJoined = hyprcapture::joinOcrText(enResp.results);
    const QString enLower = QString::fromStdString(enJoined).toLower();
    require(enLower.contains(QStringLiteral("explore")) && enLower.contains(QStringLiteral("mountains")),
            "scene OCR missed top headline on busy photo: " + enJoined);
    require(enLower.contains(QStringLiteral("summer")) && enLower.contains(QStringLiteral("2026")),
            "scene OCR missed tilted (-6.5 deg) banner on busy photo: " + enJoined);
    require(enLower.contains(QStringLiteral("photos")) && enLower.contains(QStringLiteral("clear")),
            "scene OCR missed bottom shadowed caption on busy photo: " + enJoined);

    require(enResp.results.size() == 3,
            "expected exactly 3 clean scene lines on busy photo (no punctuation noise!), got " +
                std::to_string(enResp.results.size()) + ": " + enJoined);
    std::size_t enWords = 0;
    for (const auto& ln : enResp.results)
        enWords += ln.words.size();
    require(enWords >= 10, "expected >= 10 per-word CTC polygons on busy photo, got " + std::to_string(enWords));

    QElapsedTimer tWarm;
    tWarm.start();
    const auto trResp = hyprcapture::runOcrEngine(trPng.toStdString(), sceneCfg);
    const qint64 warmMs = tWarm.elapsed();
    require(static_cast<bool>(trResp), "scene OCR on busy Turkish photo failed: " + trResp.error);
    const std::string trJoined = hyprcapture::joinOcrText(trResp.results);
    require((trJoined.find("İstanbul") != std::string::npos || trJoined.find("istanbul") != std::string::npos) &&
                trJoined.find("Güneşli") != std::string::npos && trJoined.find("Öğle") != std::string::npos,
            "scene OCR missed Turkish headline on busy poster: " + trJoined);
    require(trJoined.find("Şehir") != std::string::npos && trJoined.find("Dağlık") != std::string::npos &&
                trJoined.find("Ülke") != std::string::npos,
            "scene OCR missed Turkish middle line on busy poster: " + trJoined);
    require(trJoined.find("ÇAĞRI") != std::string::npos && trJoined.find("İŞLEM") != std::string::npos &&
                trJoined.find("ŞUBAT") != std::string::npos && trJoined.find("2026") != std::string::npos,
            "scene OCR missed bottom line on busy poster: " + trJoined);
    for (const char* ch : {"İ", "Ğ", "ğ", "Ü", "ü", "Ş", "ş", "Ö", "Ç", "ç", "ı"}) {
        require(trJoined.find(ch) != std::string::npos,
                std::string("scene OCR missing Turkish char '") + ch + "' on busy photo: " + trJoined);
    }
    std::cout << "[PASS] PP-OCRv5 scene-text OCR on busy photos: EN(cold=" << coldMs << "ms, lines="
              << enResp.results.size() << ", words=" << enWords << ") + TR(warm=" << warmMs
              << "ms, all Turkish diacritics intact!)" << std::endl;

    // 2. Also verify upgraded Tesseract fallback (`ocr_engine = tesseract` w/ CLAHE + inverted sparse pass)
    hyprcapture::OcrConfig tessCfg = sceneCfg;
    tessCfg.engine = "tesseract";
    const auto tessResp = hyprcapture::runOcrEngine(enPng.toStdString(), tessCfg);
    require(static_cast<bool>(tessResp), "upgraded tesseract fallback failed: " + tessResp.error);
    const QString tessLower = QString::fromStdString(hyprcapture::joinOcrText(tessResp.results)).toLower();
    require(tessLower.contains(QStringLiteral("explore")) || tessLower.contains(QStringLiteral("photos")),
            "upgraded tesseract fallback missed all busy-photo text: " + hyprcapture::joinOcrText(tessResp.results));
    std::cout << "[PASS] Upgraded Tesseract CLAHE/inverted fallback verified on busy photo (lines="
              << tessResp.results.size() << ")" << std::endl;

    QFile::remove(enPng);
    QFile::remove(trPng);
    QDir().rmdir(tmpBase);

    // 3. Interactive Live Text + Per-Word Selection + Frosted-Pill Translated Overlay on Busy Photo!
    hyprcapture::TranslateConfig trCfg;
    trCfg.mode = "on";
    trCfg.engine = "auto";
    trCfg.sourceLanguage = "auto";
    trCfg.targetLanguage = "auto";
    trCfg.model = "nllb-600m";
    trCfg.timeout = 30;

    auto imgToLayer = [](AnnotationEditor& ed, QWidget* layer, const QSize& imgSz, const QPointF& imgPt) -> QPointF {
        const QRect cr = ed.canvasGeometry();
        const double vx = cr.left() + (imgPt.x() / std::max(1, imgSz.width())) * cr.width();
        const double vy = cr.top() + (imgPt.y() / std::max(1, imgSz.height())) * cr.height();
        return QPointF(layer->mapFrom(&ed, QPoint(qRound(vx), qRound(vy))));
    };

    auto findWordImageRect = [](const hyprcapture::ui::LiveTextLayout& layout, const QString& target) -> QRectF {
        for (const auto& run : layout.runs) {
            for (const auto& w : run.words) {
                const QString wt = layout.text.mid(w.begin, w.end - w.begin).trimmed();
                if (wt.compare(target, Qt::CaseInsensitive) == 0 ||
                    wt.contains(target, Qt::CaseInsensitive)) {
                    const QPointF tl = run.fromUnit.map(QPointF(w.x0, 0.0));
                    const QPointF tr = run.fromUnit.map(QPointF(w.x1, 0.0));
                    const QPointF br = run.fromUnit.map(QPointF(w.x1, 1.0));
                    const QPointF bl = run.fromUnit.map(QPointF(w.x0, 1.0));
                    const double minX = std::min({tl.x(), tr.x(), br.x(), bl.x()});
                    const double maxX = std::max({tl.x(), tr.x(), br.x(), bl.x()});
                    const double minY = std::min({tl.y(), tr.y(), br.y(), bl.y()});
                    const double maxY = std::max({tl.y(), tr.y(), br.y(), bl.y()});
                    return QRectF(minX, minY, maxX - minX, maxY - minY);
                }
            }
        }
        return {};
    };

    auto clearDaemonClipboard = [] {
        (void)hyprcapture::plasma::sendDaemonRequest("{\"command\":\"clipboard_clear\"}", 3000, false);
    };
    auto readDaemonClipboardText = []() -> QString {
        const auto snap = hyprcapture::ui::captureClipboardSnapshotData();
        return snap.valid ? snap.text : QString{};
    };

    {
        AnnotationEditor editor;
        editor.resize(1320, 780);
        editor.setImage(enPhoto);
        editor.setOcrConfig(sceneCfg, hyprcapture::NotificationBackend::System, true);
        editor.setTranslateConfig(trCfg);
        editor.show();
        processFor(160);

        editor.activateLiveText();
        auto* liveText = editor.findChild<hyprcapture::ui::LiveTextLayer*>(QStringLiteral("liveTextLayer"));
        require(liveText != nullptr, "scene photo liveTextLayer missing");
        for (int i = 0; i < 200 && (liveText->busy() || liveText->textLayout().runs.empty()); ++i)
            processFor(50);
        require(!liveText->busy() && liveText->textLayout().runs.size() >= 3,
                "LiveTextLayer scene OCR did not detect all 3 photo lines (runs=" +
                    std::to_string(liveText->textLayout().runs.size()) + ")");

        const auto& layout = liveText->textLayout();
        const QRectF rExplore = findWordImageRect(layout, QStringLiteral("EXPLORE"));
        const QRectF rMountains = findWordImageRect(layout, QStringLiteral("MOUNTAINS"));
        const QRectF rSummer = findWordImageRect(layout, QStringLiteral("SUMMER"));
        require(!rExplore.isEmpty() && !rMountains.isEmpty() && !rSummer.isEmpty(),
                "per-word CTC boxes missing on photo layout: " + layout.text.toStdString());

        // Hover over tilted 'SUMMER' word -> IBeam cursor!
        const QPointF hoverTilted = imgToLayer(editor, liveText, enPhoto.size(), rSummer.center());
        QMouseEvent hv(QEvent::MouseMove, hoverTilted, QPointF(liveText->mapToGlobal(hoverTilted.toPoint())),
                       Qt::NoButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &hv);
        processFor(40);
        require(liveText->cursor().shape() == Qt::IBeamCursor,
                "expected Qt::IBeamCursor over tilted photo word 'SUMMER'");

        // Drag-select top photo headline ("EXPLORE THE WILD MOUNTAINS") + open Turkish selection translation card!
        const QPointF sPt = imgToLayer(editor, liveText, enPhoto.size(), QPointF(rExplore.left() + 2.0, rExplore.center().y()));
        const QPointF ePt = imgToLayer(editor, liveText, enPhoto.size(), QPointF(rMountains.right() - 2.0, rMountains.center().y()));
        QMouseEvent pEv(QEvent::MouseButtonPress, sPt, QPointF(liveText->mapToGlobal(sPt.toPoint())), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent mEv(QEvent::MouseMove, ePt, QPointF(liveText->mapToGlobal(ePt.toPoint())), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent rEv(QEvent::MouseButtonRelease, ePt, QPointF(liveText->mapToGlobal(ePt.toPoint())), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &pEv);
        QCoreApplication::sendEvent(liveText, &mEv);
        QCoreApplication::sendEvent(liveText, &rEv);
        processFor(120);

        const QString selPhoto = liveText->selectedText().trimmed();
        require(selPhoto.toLower().contains(QStringLiteral("explore")) &&
                selPhoto.toLower().contains(QStringLiteral("mountains")),
                "photo drag selection mismatch: '" + selPhoto.toStdString() + "'");

        int trReady = 0;
        QObject::connect(liveText, &hyprcapture::ui::LiveTextLayer::translationReady, [&] { ++trReady; });
        auto* trSelBtn = liveText->findChild<QPushButton*>(QStringLiteral("liveTextTranslateSelection"));
        require(trSelBtn != nullptr && trSelBtn->isVisible(), "liveTextTranslateSelection missing on photo");
        trSelBtn->click();
        for (int i = 0; i < 300 && trReady == 0; ++i)
            processFor(50);
        require(trReady > 0 && editor.isTranslateCardVisible(), "photo selection translation card failed");
        processFor(100);

        // Save Screenshot #1: Busy photo with scene-text word polygons + selection + Turkish translation card!
        editor.repaint();
        processFor(60);
        require(editor.grab().save(selShotOut, "PNG"), "failed to save photo selection screenshot");

        // Close card and verify Ctrl+C copies selected photo text to persistent daemon clipboard
        QKeyEvent escCard(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &escCard);
        processFor(80);
        require(!editor.isTranslateCardVisible(), "Esc did not close photo translation card");

        clearDaemonClipboard();
        processFor(80);
        QKeyEvent ctrlC(QEvent::KeyPress, Qt::Key_C, Qt::ControlModifier);
        QCoreApplication::sendEvent(liveText, &ctrlC);
        processFor(120);
        require(readDaemonClipboardText().trimmed() == selPhoto,
                "Ctrl+C on photo selection copied wrong text: '" + readDaemonClipboardText().toStdString() + "'");

        // Trigger full-image Turkish frosted-pill translated overlay on busy photo (incl. rotated -6.5 deg pill!)
        const int beforeOv = trReady;
        liveText->translateImage();
        for (int i = 0; i < 400 && (trReady == beforeOv || !editor.isTranslatedOverlayActive()); ++i)
            processFor(50);
        require(editor.isTranslatedOverlayActive() && trReady > beforeOv, "photo translated overlay did not activate");
        processFor(120);

        require(liveText->textLayout().runs.size() >= 3,
                "photo translated overlay missing runs (got " + std::to_string(liveText->textLayout().runs.size()) + ")");
        // Verify ALL-CAPS normalization produced idiomatic Turkish ('Vahşi dağları keşfedin', NOT 'Yabancı')!
        const QString photoTrLower = liveText->textLayout().text.toLower();
        require(photoTrLower.contains(QStringLiteral("vahşi")) && !photoTrLower.contains(QStringLiteral("yabancı")),
                "photo ALL-CAPS translation regressed (expected 'vahşi', not 'yabancı'): " +
                    liveText->textLayout().text.toStdString());
        auto* modeBar = liveText->findChild<QFrame*>(QStringLiteral("liveTextModeBar"));
        require(modeBar != nullptr && modeBar->isVisible() && !liveText->isModeBarExpanded(),
                "photo mode bar should stay collapsed as bottom-right symbol");
        const QRect mbInEd(liveText->mapTo(&editor, modeBar->geometry().topLeft()), modeBar->size());
        require(!mbInEd.intersects(editor.toolbarGeometry()), "photo collapsed symbol overlapped toolbar");

        // Save Screenshot #2: Frosted-pill + rotated -6.5 deg in-place Turkish translation overlay over busy photo!
        editor.repaint();
        processFor(60);
        require(editor.grab().save(ovShotOut, "PNG"), "failed to save photo translated overlay screenshot");

        // Verify non-destructive export compositing + genuine translucent blurred-glass backdrop + centering!
        const QImage resPhoto = editor.resultImage();
        const int diffTr = countDiffPixels(enPhoto, resPhoto);
        require(diffTr > 10000, "photo resultImage() did not composite frosted translated pills (diff=" + std::to_string(diffTr) + ")");

        int maxBackdropSpread = 0;
        for (const auto& run : liveText->textLayout().runs) {
            const QRectF rr = run.area.boundingRect();
            require(std::abs(rr.center().x() - enPhoto.width() * 0.5) <= 45.0,
                    "photo translated line not horizontally centered: cx=" + std::to_string(rr.center().x()));
            // Inspect horizontal top/bottom glass-pill padding strips (away from tilted run diagonal)
            if (rr.top() < 160.0 || rr.top() > 480.0) {
                for (int yOff : {-3, 3}) {
                    const int sy = std::clamp(yOff < 0 ? qFloor(rr.top()) + yOff : qCeil(rr.bottom()) + yOff,
                                              1, resPhoto.height() - 2);
                    int minR = 255, maxR = 0, minG = 255, maxG = 0, minB = 255, maxB = 0;
                    const int x0 = std::clamp(qCeil(rr.left()) + 8, 1, resPhoto.width() - 2);
                    const int x1 = std::clamp(qFloor(rr.right()) - 8, x0, resPhoto.width() - 2);
                    for (int sx = x0; sx <= x1; sx += 4) {
                        const QRgb px = resPhoto.pixel(sx, sy);
                        minR = std::min(minR, qRed(px)); maxR = std::max(maxR, qRed(px));
                        minG = std::min(minG, qGreen(px)); maxG = std::max(maxG, qGreen(px));
                        minB = std::min(minB, qBlue(px)); maxB = std::max(maxB, qBlue(px));
                    }
                    const int spread = (maxR - minR) + (maxG - minG) + (maxB - minB);
                    maxBackdropSpread = std::max(maxBackdropSpread, spread);
                }
            }
        }
        require(maxBackdropSpread >= 12,
                "photo translated glass pills appear opaque/flat instead of translucent blurred backdrop (maxSpread=" +
                    std::to_string(maxBackdropSpread) + ")");
        std::cout << "[PASS] Photo translucent frosted-glass backdrop & centering verified (maxBackdropSpread="
                  << maxBackdropSpread << ", diff=" << diffTr << ")" << std::endl;

        // Verify selecting a translated Turkish word directly on top of the translated photo works!
        const QRectF firstTrRect = liveText->textLayout().runs.front().area.boundingRect();
        const QPointF ts = imgToLayer(editor, liveText, enPhoto.size(), QPointF(firstTrRect.left() + 2.0, firstTrRect.center().y()));
        const QPointF te = imgToLayer(editor, liveText, enPhoto.size(), QPointF(firstTrRect.right() - 2.0, firstTrRect.center().y()));
        QMouseEvent tp(QEvent::MouseButtonPress, ts, QPointF(liveText->mapToGlobal(ts.toPoint())), Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent tm(QEvent::MouseMove, te, QPointF(liveText->mapToGlobal(te.toPoint())), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QMouseEvent tr(QEvent::MouseButtonRelease, te, QPointF(liveText->mapToGlobal(te.toPoint())), Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QCoreApplication::sendEvent(liveText, &tp);
        QCoreApplication::sendEvent(liveText, &tm);
        QCoreApplication::sendEvent(liveText, &tr);
        processFor(80);
        require(liveText->selectedText().trimmed().size() >= 4,
                "failed to select translated text on photo overlay: '" + liveText->selectedText().toStdString() + "'");

        liveText->setTranslatedView(false);
        processFor(60);
        require(countDiffPixels(enPhoto, editor.resultImage()) == 0,
                "returning photo overlay to Original left residue in resultImage()");

        std::cout << "[PASS] Interactive photo Live Text + rotated -6.5 deg frosted-pill Turkish overlay + selection + export verified" << std::endl;

        editor.hide();
        processFor(60);
    }

    hyprcapture::releaseOcrCache();
    hyprcapture::releaseTranslateCache();
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "usage: plasma_cpp_qa --make-assets|--unit|--clip-writer|--clip-reader|--test-window|--live-scroll|--region-shot|--live-text-qa ..." << std::endl;
        return 64;
    }
    const std::string mode = argv[1];
    if (mode == "--make-assets") {
        QGuiApplication app(argc, argv);
        require(argc >= 3, "--make-assets requires <dir>");
        return cmdMakeAssets(QString::fromUtf8(argv[2]));
    }
    if (mode == "--unit") {
        require(argc >= 3, "--unit requires <tmp_dir>");
        return cmdUnit(argc, argv, QString::fromUtf8(argv[2]));
    }
    if (mode == "--clip-writer") return cmdClipWriter(argc, argv);
    if (mode == "--clip-reader") return cmdClipReader(argc, argv);
    if (mode == "--test-window") return cmdTestWindow(argc, argv);
    if (mode == "--live-scroll") return cmdLiveScroll(argc, argv);
    if (mode == "--region-shot") return cmdRegionShot(argc, argv);
    if (mode == "--live-text-qa") return cmdLiveTextQa(argc, argv);
    if (mode == "--translate-qa") return cmdTranslateQa(argc, argv);
    if (mode == "--modebar-qa") return cmdModeBarQa(argc, argv);
    if (mode == "--scene-photo-qa") return cmdScenePhotoQa(argc, argv);
    die("unknown mode: " + mode);
    return 64;
}
