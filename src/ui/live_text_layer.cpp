#include "ui/live_text_layer.hpp"
#include "shared/ocr_engine.hpp"
#include "shared/ocr_refine.hpp"
#include "shared/ocr_scene.hpp"
#include "shared/translate_engine.hpp"
#include "ui/clipboard_utils.hpp"
#include "ui/hdr_image.hpp"
#include "ui/i18n.hpp"
#include "ui/material_icon.hpp"
#include "ui/screenshot_notification.hpp"
#include <QApplication>
#include <QContextMenuEvent>
#include <QDebug>
#include <QFile>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLinearGradient>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QRegion>
#include <QResizeEvent>
#include <QScopeGuard>
#include <QSignalBlocker>
#include <QStyle>
#include <QTextBoundaryFinder>
#include <QTextDocument>
#include <QTextLayout>
#include <QTextOption>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <cmath>
#include <numbers>
#include <tuple>

namespace hyprcapture::ui {
namespace {
// All OCR animation durations (milliseconds) live here.
constexpr struct {
    int dim = 180, scan = 1100, stagger = 14, staggerCap = 350, reveal = 160, glow = 450;
    int off = 140, copy = 220, flashIn = 120, flashHold = 220, flashOut = 280;
    int toastIn = 160, toastHold = 1200, toastOut = 220, shake = 240;
} timing;

auto configKey(const OcrConfig& c) {
    return std::tuple(c.mode, c.engine, c.languages, c.command, c.output, c.timeout, c.apiUrl, c.apiKey);
}
auto translateConfigKey(const TranslateConfig& c) {
    return std::tuple(c.mode, c.engine, c.sourceLanguage, c.targetLanguage, c.model, c.modelDir, c.ollamaUrl, c.command, c.timeout);
}

QString ocrErrorText(const std::string& error) {
    const auto text = QString::fromStdString(error);
    for (const auto& [prefix, pattern] : {
             std::pair{"OCR API returned HTTP ", "OCR API returned HTTP %1"},
             {"OCR API unreachable: ", "OCR API unreachable: %1"},
             {"OCR API: ", "OCR API: %1"},
             {"OCR engine not found: ", "OCR engine not found: %1"},
             {"OCR exited with status ", "OCR exited with status %1"}}) {
        const auto start = QString::fromLatin1(prefix);
        if (text.startsWith(start)) return uiText(pattern).arg(text.mid(start.size()));
    }
    return uiText(text);
}

QPointF polygonCentroid(const QPainterPath& path) {
    const auto polygon = path.toFillPolygon();
    qreal twiceArea = 0; QPointF weighted;
    for (int i = 0; i < polygon.size(); ++i) {
        const auto a = polygon[i], b = polygon[(i + 1) % polygon.size()];
        const qreal cross = a.x() * b.y() - b.x() * a.y();
        twiceArea += cross; weighted += (a + b) * cross;
    }
    return qFuzzyIsNull(twiceArea) ? path.boundingRect().center() : weighted / (3 * twiceArea);
}

qreal outCubic(qreal t) { return QEasingCurve(QEasingCurve::OutCubic).valueForProgress(std::clamp(t, 0.0, 1.0)); }

struct PlateColors {
    QColor rawBg;
    QColor bg;
    QColor border;
    QColor fg;
    QColor textShadow;
    bool bold = false;
    double fgCoverage = 0.0;
    bool busyBackground = false;
    bool darkBackdrop = true;
    std::vector<double> measuredInkHeights;
    double measuredFirstInkTop = -1.0;
    double measuredFirstInkBottom = -1.0;
    double measuredInkLeft = -1.0;
};

QIcon translateSymbolIcon(const QColor& ink) {
    QByteArray svg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" height="24" viewBox="0 -960 960 960" width="24"><path d="m476-80 182-480h84L924-80h-84l-43-122H603L560-80h-84ZM160-200l-56-56 202-202q-35-35-63.5-80T190-640h84q20 39 40 68t48 58q33-33 68.5-92.5T484-720H40v-80h280v-80h80v80h280v80H564q-21 72-63 148t-83 116l96 98-30 82-122-125-202 201Zm468-72h144l-72-204-72 204Z"/></svg>)svg");
    svg.replace("<svg ", QByteArray("<svg fill=\"") + ink.name().toUtf8() + "\" ");
    return QIcon(new MaterialIconEngine(std::move(svg)));
}

QIcon closeSymbolIcon(const QColor& ink) {
    QByteArray svg(R"svg(<svg xmlns="http://www.w3.org/2000/svg" height="24" viewBox="0 -960 960 960" width="24"><path d="m256-200-56-56 224-224-224-224 56-56 224 224 224-224 56 56-224 224 224 224-56 56-224-224-224 224Z"/></svg>)svg");
    svg.replace("<svg ", QByteArray("<svg fill=\"") + ink.name().toUtf8() + "\" ");
    return QIcon(new MaterialIconEngine(std::move(svg)));
}

double relativeLuminance(const QColor& c) {
    auto lin = [](double v) {
        return v <= 0.03928 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
    };
    return 0.2126 * lin(c.redF()) + 0.7152 * lin(c.greenF()) + 0.0722 * lin(c.blueF());
}

double contrastRatio(const QColor& a, const QColor& b) {
    const double l1 = relativeLuminance(a);
    const double l2 = relativeLuminance(b);
    return (std::max(l1, l2) + 0.05) / (std::min(l1, l2) + 0.05);
}

int manhattanColorDist(QRgb px, const QColor& ref) {
    return std::abs(qRed(px) - ref.red()) + std::abs(qGreen(px) - ref.green()) + std::abs(qBlue(px) - ref.blue());
}

PlateColors samplePlateColors(const QImage& base, const QRectF& rect,
                              const std::vector<LiveTextLayout::Block::LineMetric>& lines) {
    if (base.isNull() || base.width() <= 0 || base.height() <= 0) {
        return {QColor(24, 28, 36, 255), QColor(24, 28, 36, 198), QColor(255, 255, 255, 24),
                QColor("#f4f6fa"), QColor(0, 0, 0, 0), false, 0.0, false, true, {}, -1.0, -1.0, -1.0};
    }
    const QRect bounds = base.rect();
    const QRect r = rect.toAlignedRect().intersected(bounds);
    if (!r.isValid()) {
        return {QColor(24, 28, 36, 255), QColor(24, 28, 36, 198), QColor(255, 255, 255, 24),
                QColor("#f4f6fa"), QColor(0, 0, 0, 0), false, 0.0, false, true, {}, -1.0, -1.0, -1.0};
    }

    std::vector<int> rs, gs, bs;
    std::vector<double> lums;
    rs.reserve(80); gs.reserve(80); bs.reserve(80); lums.reserve(80);
    auto sample = [&](int x, int y) {
        x = std::clamp(x, bounds.left(), bounds.right());
        y = std::clamp(y, bounds.top(), bounds.bottom());
        const QRgb px = base.pixel(x, y);
        const int rv = qRed(px), gv = qGreen(px), bv = qBlue(px);
        rs.push_back(rv);
        gs.push_back(gv);
        bs.push_back(bv);
        lums.push_back(0.2126 * rv + 0.7152 * gv + 0.0722 * bv);
    };

    const int topY = std::max(bounds.top(), r.top() - 3);
    const int botY = std::min(bounds.bottom(), r.bottom() + 3);
    const int leftX = std::max(bounds.left(), r.left() - 3);
    const int rightX = std::min(bounds.right(), r.right() + 3);
    const int xSteps = std::max(4, std::min(24, r.width() / 8));
    for (int i = 0; i <= xSteps; ++i) {
        const int x = r.left() + (r.width() * i) / xSteps;
        sample(x, topY);
        sample(x, botY);
    }
    const int ySteps = std::max(2, std::min(12, r.height() / 8));
    for (int i = 0; i <= ySteps; ++i) {
        const int y = r.top() + (r.height() * i) / ySteps;
        sample(leftX, y);
        sample(rightX, y);
    }

    auto medianOf = [](std::vector<int> v) {
        if (v.empty()) return 28;
        const auto mid = v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2);
        std::nth_element(v.begin(), mid, v.end());
        return *mid;
    };
    auto channelSpread = [](std::vector<int> v) {
        if (v.size() < 4) return 0.0;
        std::sort(v.begin(), v.end());
        return static_cast<double>(v[(v.size() * 85) / 100] - v[(v.size() * 15) / 100]);
    };
    auto stdDevOf = [](const std::vector<int>& v) {
        if (v.size() < 2) return 0.0;
        double mean = 0.0;
        for (int x : v) mean += x;
        mean /= static_cast<double>(v.size());
        double var = 0.0;
        for (int x : v) {
            const double d = static_cast<double>(x) - mean;
            var += d * d;
        }
        return std::sqrt(var / static_cast<double>(v.size()));
    };

    const int rMed = medianOf(rs), gMed = medianOf(gs), bMed = medianOf(bs);
    const QColor rawBg(rMed, gMed, bMed, 255);
    const double lum = 0.2126 * rMed + 0.7152 * gMed + 0.0722 * bMed;

    // Measure local background texture/gradient variance around the text block.
    const double sdR = stdDevOf(rs), sdG = stdDevOf(gs), sdB = stdDevOf(bs);
    const double rgbStdDev = std::sqrt((sdR * sdR + sdG * sdG + sdB * sdB) / 3.0);
    const double maxChannelIqr = std::max({channelSpread(rs), channelSpread(gs), channelSpread(bs)});
    double lumIqr = 0.0;
    if (lums.size() >= 4) {
        std::sort(lums.begin(), lums.end());
        lumIqr = lums[(lums.size() * 85) / 100] - lums[(lums.size() * 15) / 100];
    }
    const bool busyBackground = (rgbStdDev >= 20.0 || lumIqr >= 22.0 || maxChannelIqr >= 28.0);

    // Sample interior pixels across the block's line boxes to measure true tight ink span,
    // stroke density (boldness), and original foreground ink color — engine-independent
    // so unclipped neural DBNet++ polygons and tight Tesseract boxes produce identical typography.
    std::vector<QRect> sampleRects;
    if (!lines.empty()) {
        for (const auto& lm : lines) {
            const QRect lr = lm.rect.toAlignedRect().intersected(bounds);
            if (lr.isValid()) sampleRects.push_back(lr);
        }
    }
    if (sampleRects.empty())
        sampleRects.push_back(r);

    std::vector<double> measuredInkHeights;
    double measuredFirstInkTop = -1.0;
    double measuredFirstInkBottom = -1.0;
    double measuredInkLeft = -1.0;
    std::vector<QRect> tightInkRects;
    tightInkRects.reserve(sampleRects.size());

    if (!busyBackground) {
        for (const QRect& sr : sampleRects) {
            const int sxStep = std::max(1, sr.width() / 120);
            int minInkY = sr.bottom() + 1;
            int maxInkY = sr.top() - 1;
            int minInkX = sr.right() + 1;
            int maxInkX = sr.left() - 1;
            for (int y = sr.top(); y <= sr.bottom(); ++y) {
                int rowInk = 0;
                int rowFirstX = sr.right() + 1;
                int rowLastX = sr.left() - 1;
                for (int x = sr.left(); x <= sr.right(); x += sxStep) {
                    if (manhattanColorDist(base.pixel(x, y), rawBg) >= 85) {
                        ++rowInk;
                        rowFirstX = std::min(rowFirstX, x);
                        rowLastX = std::max(rowLastX, x);
                    }
                }
                if (rowInk >= 2) {
                    minInkY = std::min(minInkY, y);
                    maxInkY = std::max(maxInkY, y);
                    minInkX = std::min(minInkX, rowFirstX);
                    maxInkX = std::max(maxInkX, rowLastX);
                }
            }
            if (minInkY <= maxInkY && (maxInkY - minInkY + 1) >= 6) {
                const double h = static_cast<double>(maxInkY - minInkY + 1);
                measuredInkHeights.push_back(h);
                if (measuredFirstInkTop < 0.0) {
                    measuredFirstInkTop = static_cast<double>(minInkY);
                    measuredFirstInkBottom = static_cast<double>(maxInkY);
                }
                int lx = (minInkX <= maxInkX) ? minInkX : sr.left();
                // Refine coarse left ink x to 1-pixel precision for razor-sharp column alignment.
                if (minInkX <= maxInkX && sxStep > 1) {
                    const int scanStart = std::max(sr.left(), minInkX - sxStep);
                    for (int x = scanStart; x < minInkX; ++x) {
                        bool hit = false;
                        for (int y = minInkY; y <= maxInkY; ++y) {
                            if (manhattanColorDist(base.pixel(x, y), rawBg) >= 85) {
                                hit = true;
                                break;
                            }
                        }
                        if (hit) {
                            lx = x;
                            break;
                        }
                    }
                }
                if (measuredInkLeft < 0.0)
                    measuredInkLeft = static_cast<double>(lx);
                else
                    measuredInkLeft = std::min(measuredInkLeft, static_cast<double>(lx));
                const int rx = (minInkX <= maxInkX) ? maxInkX : sr.right();
                tightInkRects.emplace_back(lx, minInkY, rx - lx + 1, maxInkY - minInkY + 1);
            } else {
                measuredInkHeights.push_back(static_cast<double>(sr.height()));
                tightInkRects.push_back(sr);
            }
        }
    } else {
        tightInkRects = sampleRects;
    }

    std::vector<std::tuple<int, int, int, int>> fgSamples;
    int totalInterior = 0;
    int strongInk = 0;
    for (const QRect& sr : tightInkRects) {
        const int sxStep = std::max(1, sr.width() / 90);
        const int syStep = std::max(1, sr.height() / 24);
        for (int y = sr.top(); y <= sr.bottom(); y += syStep) {
            for (int x = sr.left(); x <= sr.right(); x += sxStep) {
                ++totalInterior;
                const QRgb px = base.pixel(x, y);
                const int d = manhattanColorDist(px, rawBg);
                if (d >= 110) {
                    ++strongInk;
                    fgSamples.emplace_back(d, qRed(px), qGreen(px), qBlue(px));
                }
            }
        }
    }
    const double fgCoverage = totalInterior > 0 ? static_cast<double>(strongInk) / static_cast<double>(totalInterior) : 0.0;

    QColor sampledFg;
    bool hasSampledFg = false;
    if (fgSamples.size() >= 12) {
        // Use the top 35% highest-contrast ink pixels (core glyph strokes, excluding anti-aliased fringe).
        std::sort(fgSamples.begin(), fgSamples.end(), [](const auto& a, const auto& b) {
            return std::get<0>(a) > std::get<0>(b);
        });
        const std::size_t coreCount = std::max<std::size_t>(4, fgSamples.size() * 35 / 100);
        std::vector<int> fr, fgv, fb;
        fr.reserve(coreCount); fgv.reserve(coreCount); fb.reserve(coreCount);
        for (std::size_t i = 0; i < coreCount; ++i) {
            fr.push_back(std::get<1>(fgSamples[i]));
            fgv.push_back(std::get<2>(fgSamples[i]));
            fb.push_back(std::get<3>(fgSamples[i]));
        }
        sampledFg = QColor(medianOf(fr), medianOf(fgv), medianOf(fb));
        hasSampledFg = true;
    }

    if (busyBackground) {
        // High-variance photo / poster / gradient / meme: genuine translucent frosted glass
        // (alpha 148..158 over a real blurred backdrop patch) + subtle rim + crisp text shadow.
        const double fgLum = hasSampledFg
            ? (0.2126 * sampledFg.red() + 0.7152 * sampledFg.green() + 0.0722 * sampledFg.blue())
            : (lum < 155.0 ? 245.0 : 20.0);
        const bool useDarkPill = (lum < 155.0) || (fgLum > lum + 25.0);
        QColor pillBg;
        QColor pillBorder;
        QColor pillFg;
        QColor pillShadow;
        if (useDarkPill) {
            const int pr = std::clamp(qRound(12 * 0.80 + rMed * 0.20), 8, 48);
            const int pg = std::clamp(qRound(16 * 0.80 + gMed * 0.20), 10, 52);
            const int pb = std::clamp(qRound(24 * 0.80 + bMed * 0.20), 14, 62);
            pillBg = QColor(pr, pg, pb, 150);
            pillBorder = QColor(255, 255, 255, 48);
            pillFg = QColor("#f8fafc");
            pillShadow = QColor(0, 0, 0, 120);
        } else {
            const int pr = std::clamp(qRound(248 * 0.82 + rMed * 0.18), 226, 254);
            const int pg = std::clamp(qRound(250 * 0.82 + gMed * 0.18), 228, 254);
            const int pb = std::clamp(qRound(253 * 0.82 + bMed * 0.18), 232, 255);
            pillBg = QColor(pr, pg, pb, 156);
            pillBorder = QColor(15, 23, 42, 30);
            pillFg = QColor("#0f172a");
            pillShadow = QColor(255, 255, 255, 100);
        }
        // Verify effective blended legibility over ambient photo tone while staying cleanly translucent.
        const double a = pillBg.alphaF();
        const QColor blended(
            qRound(pillBg.red() * a + rMed * (1.0 - a)),
            qRound(pillBg.green() * a + gMed * (1.0 - a)),
            qRound(pillBg.blue() * a + bMed * (1.0 - a)));
        if (contrastRatio(blended, pillFg) < 5.5) {
            pillBg.setAlpha(164);
            pillFg = useDarkPill ? QColor("#ffffff") : QColor("#0b111b");
        }
        return {rawBg, pillBg, pillBorder, pillFg, pillShadow, false, fgCoverage, true, useDarkPill, {}, -1.0, -1.0, -1.0};
    }

    QColor fg = (lum < 140.0) ? QColor("#f4f6fa") : QColor("#181c22");
    if (hasSampledFg && contrastRatio(rawBg, sampledFg) >= 4.5)
        fg = sampledFg;

    const bool bold = fgCoverage >= 0.34;
    const QColor flatTint(rMed, gMed, bMed, 196);
    const QColor flatBorder = (lum < 140.0) ? QColor(255, 255, 255, 16) : QColor(15, 23, 42, 15);
    return {rawBg, flatTint, flatBorder, fg, QColor(0, 0, 0, 0), bold, fgCoverage, false, lum < 140.0,
            std::move(measuredInkHeights), measuredFirstInkTop, measuredFirstInkBottom, measuredInkLeft};
}

// Fast O(W*H) 3-pass separable sliding-window box blur (Gaussian approximation) with zero extra deps.
void blurImageFast(QImage& img, int radius) {
    if (img.isNull() || img.width() <= 1 || img.height() <= 1 || radius <= 0)
        return;
    if (img.format() != QImage::Format_ARGB32_Premultiplied && img.format() != QImage::Format_ARGB32)
        img = img.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    const int w = img.width();
    const int h = img.height();
    const int r = std::clamp(radius, 1, 24);
    const int d = 2 * r + 1;
    QImage tmp(w, h, QImage::Format_ARGB32_Premultiplied);

    for (int pass = 0; pass < 3; ++pass) {
        // Horizontal pass: img -> tmp
        for (int y = 0; y < h; ++y) {
            const QRgb* sRow = reinterpret_cast<const QRgb*>(img.constScanLine(y));
            QRgb* dRow = reinterpret_cast<QRgb*>(tmp.scanLine(y));
            int sumR = qRed(sRow[0]) * (r + 1);
            int sumG = qGreen(sRow[0]) * (r + 1);
            int sumB = qBlue(sRow[0]) * (r + 1);
            for (int k = 1; k <= r; ++k) {
                const QRgb p = sRow[std::min(k, w - 1)];
                sumR += qRed(p);
                sumG += qGreen(p);
                sumB += qBlue(p);
            }
            for (int x = 0; x < w; ++x) {
                dRow[x] = qRgba((sumR + r) / d, (sumG + r) / d, (sumB + r) / d, 255);
                const QRgb pOut = sRow[std::max(0, x - r)];
                const QRgb pIn = sRow[std::min(w - 1, x + r + 1)];
                sumR += qRed(pIn) - qRed(pOut);
                sumG += qGreen(pIn) - qGreen(pOut);
                sumB += qBlue(pIn) - qBlue(pOut);
            }
        }
        // Vertical pass: tmp -> img
        const int tmpStride = tmp.bytesPerLine() / 4;
        const int imgStride = img.bytesPerLine() / 4;
        const QRgb* tmpBase = reinterpret_cast<const QRgb*>(tmp.constBits());
        QRgb* imgBase = reinterpret_cast<QRgb*>(img.bits());
        for (int x = 0; x < w; ++x) {
            const QRgb first = tmpBase[x];
            int sumR = qRed(first) * (r + 1);
            int sumG = qGreen(first) * (r + 1);
            int sumB = qBlue(first) * (r + 1);
            for (int k = 1; k <= r; ++k) {
                const QRgb p = tmpBase[std::min(k, h - 1) * tmpStride + x];
                sumR += qRed(p);
                sumG += qGreen(p);
                sumB += qBlue(p);
            }
            for (int y = 0; y < h; ++y) {
                imgBase[y * imgStride + x] = qRgba((sumR + r) / d, (sumG + r) / d, (sumB + r) / d, 255);
                const QRgb pOut = tmpBase[std::max(0, y - r) * tmpStride + x];
                const QRgb pIn = tmpBase[std::min(h - 1, y + r + 1) * tmpStride + x];
                sumR += qRed(pIn) - qRed(pOut);
                sumG += qGreen(pIn) - qGreen(pOut);
                sumB += qBlue(pIn) - qBlue(pOut);
            }
        }
    }
}

QImage makeBlurredBackdrop(const QImage& base, const QRectF& plateRect, double angleDeg, const QPointF& pivot,
                           int radius, bool suppressFlatInk, const QColor& rawBg) {
    if (base.isNull() || plateRect.width() < 2.0 || plateRect.height() < 2.0)
        return {};
    const int r = std::clamp(radius, 6, 16);
    const int targetW = std::max(1, qCeil(plateRect.width()));
    const int targetH = std::max(1, qCeil(plateRect.height()));
    const int margin = r;
    const int patchW = targetW + margin * 2;
    const int patchH = targetH + margin * 2;

    QImage patch(patchW, patchH, QImage::Format_ARGB32_Premultiplied);
    patch.fill(QColor(rawBg.red(), rawBg.green(), rawBg.blue(), 255));
    {
        QPainter p(&patch);
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        p.translate(-(plateRect.left() - margin), -(plateRect.top() - margin));
        if (std::abs(angleDeg) >= 0.5) {
            p.translate(pivot);
            p.rotate(-angleDeg);
            p.translate(-pivot);
        }
        p.drawImage(QPointF(0.0, 0.0), base);
    }

    if (suppressFlatInk) {
        // Dissolve sharp original ink pixels on uniform surfaces before blurring so subtle
        // surface gradients shine through cleanly with zero original-glyph ghosting.
        const int br = rawBg.red(), bgv = rawBg.green(), bb = rawBg.blue();
        const QRgb bgRgb = qRgba(br, bgv, bb, 255);
        for (int y = 0; y < patchH; ++y) {
            QRgb* row = reinterpret_cast<QRgb*>(patch.scanLine(y));
            for (int x = 0; x < patchW; ++x) {
                const QRgb px = row[x];
                const int dist = std::abs(qRed(px) - br) + std::abs(qGreen(px) - bgv) + std::abs(qBlue(px) - bb);
                if (dist >= 48) {
                    row[x] = bgRgb;
                } else if (dist > 24) {
                    const int t = ((dist - 24) * 255) / 24;
                    const int inv = 255 - t;
                    row[x] = qRgba(
                        (qRed(px) * inv + br * t) / 255,
                        (qGreen(px) * inv + bgv * t) / 255,
                        (qBlue(px) * inv + bb * t) / 255,
                        255);
                }
            }
        }
    } else if (targetH >= 4 && margin >= 2) {
        // On busy photos, reconstruct the continuous photo backdrop across the interior text zone
        // from the clean outer top/bottom border rings so original bright/outlined glyphs dissolve
        // completely without leaving cloudy smudges while sky/mountains/bokeh shine cleanly through.
        const int topBandStart = std::max(0, margin - std::min(margin, 6));
        const int topBandEnd = std::max(topBandStart + 1, margin - 1);
        const int botBandStart = std::min(patchH - 1, margin + targetH + 1);
        const int botBandEnd = std::min(patchH, botBandStart + std::min(margin, 6));
        std::vector<int> topR(patchW, rawBg.red()), topG(patchW, rawBg.green()), topB(patchW, rawBg.blue());
        std::vector<int> botR(patchW, rawBg.red()), botG(patchW, rawBg.green()), botB(patchW, rawBg.blue());
        for (int x = 0; x < patchW; ++x) {
            int tr = 0, tg = 0, tb = 0, tc = 0;
            for (int y = topBandStart; y < topBandEnd; ++y) {
                const QRgb p = reinterpret_cast<const QRgb*>(patch.constScanLine(y))[x];
                tr += qRed(p); tg += qGreen(p); tb += qBlue(p); ++tc;
            }
            if (tc > 0) { topR[x] = tr / tc; topG[x] = tg / tc; topB[x] = tb / tc; }
            int bvr = 0, bvg = 0, bvb = 0, bc = 0;
            for (int y = botBandStart; y < botBandEnd; ++y) {
                const QRgb p = reinterpret_cast<const QRgb*>(patch.constScanLine(y))[x];
                bvr += qRed(p); bvg += qGreen(p); bvb += qBlue(p); ++bc;
            }
            if (bc > 0) { botR[x] = bvr / bc; botG[x] = bvg / bc; botB[x] = bvb / bc; }
        }
        const int baseBlend = (targetH <= 90) ? 215 : 160; // out of 255
        for (int y = margin; y < margin + targetH; ++y) {
            QRgb* row = reinterpret_cast<QRgb*>(patch.scanLine(y));
            const double ty = static_cast<double>(y - margin) / static_cast<double>(std::max(1, targetH - 1));
            const double invTy = 1.0 - ty;
            for (int x = margin; x < margin + targetW; ++x) {
                const int estR = qRound(topR[x] * invTy + botR[x] * ty);
                const int estG = qRound(topG[x] * invTy + botG[x] * ty);
                const int estB = qRound(topB[x] * invTy + botB[x] * ty);
                const QRgb px = row[x];
                const int dist = std::abs(qRed(px) - estR) + std::abs(qGreen(px) - estG) + std::abs(qBlue(px) - estB);
                // Strongly erase outlier ink/outline strokes while keeping natural photo detail.
                const int w = (dist >= 55) ? 248 : baseBlend;
                const int invW = 255 - w;
                row[x] = qRgba(
                    (qRed(px) * invW + estR * w) / 255,
                    (qGreen(px) * invW + estG * w) / 255,
                    (qBlue(px) * invW + estB * w) / 255,
                    255);
            }
        }
    }

    blurImageFast(patch, r);
    return patch.copy(margin, margin, targetW, targetH);
}

int estimateOriginalPixelSize(const LiveTextLayout::Block& blk, const QFont& baseFont,
                              const std::vector<double>* measuredInkHeights = nullptr,
                              bool busyBackground = false) {
    if (busyBackground) {
        // On busy photos, neural DBNet++ unclipped polygons include ~15% diacritic margin.
        return std::clamp(qRound(std::max(10.0, blk.avgLineHeight) * 0.85), 11, 56);
    }
    QFont probe = baseFont;
    probe.setPixelSize(100);
    const QFontMetricsF probeFm(probe);
    const double capRatio = std::clamp(probeFm.capHeight() / 100.0, 0.58, 0.85);
    const double fullRatio = std::clamp((probeFm.capHeight() + probeFm.descent()) / 100.0, 0.80, 1.05);
    const double xRatio = std::clamp(probeFm.xHeight() / 100.0, 0.44, 0.68);
    const double mixedRatio = std::clamp((probeFm.capHeight() + probeFm.ascent()) * 0.5 / 100.0, 0.68, 0.92);

    auto lineEstimate = [&](const QString& lineText, double h) -> double {
        bool hasDesc = false;
        bool hasCapOrAsc = false;
        bool hasNonLatin = false;
        for (QChar ch : lineText) {
            const ushort u = ch.unicode();
            if (u >= 0x0400) {
                const auto script = QChar::script(u);
                if (script == QChar::Script_Han || script == QChar::Script_Hiragana ||
                    script == QChar::Script_Katakana || script == QChar::Script_Hangul ||
                    script == QChar::Script_Arabic || script == QChar::Script_Cyrillic) {
                    hasNonLatin = true;
                }
            }
            if (ch.isUpper() || ch.isDigit() ||
                ch == QLatin1Char('b') || ch == QLatin1Char('d') || ch == QLatin1Char('f') ||
                ch == QLatin1Char('h') || ch == QLatin1Char('k') || ch == QLatin1Char('l') ||
                ch == QLatin1Char('t') || u == 0x0130 || u == 0x011E || u == 0x015E) {
                hasCapOrAsc = true;
            }
            if (ch == QLatin1Char('g') || ch == QLatin1Char('j') || ch == QLatin1Char('p') ||
                ch == QLatin1Char('q') || ch == QLatin1Char('y') || ch == QLatin1Char('_') ||
                ch == QLatin1Char('(') || ch == QLatin1Char(')') || ch == QLatin1Char('[') ||
                ch == QLatin1Char(']')) {
                hasDesc = true;
            }
        }
        double ratio = mixedRatio;
        if (hasNonLatin) {
            ratio = mixedRatio;
        } else if (hasDesc && hasCapOrAsc) {
            ratio = fullRatio;
        } else if (hasCapOrAsc) {
            ratio = capRatio;
        } else if (hasDesc) {
            ratio = xRatio + (fullRatio - capRatio);
        } else {
            ratio = xRatio;
        }
        return h / std::max(0.45, ratio);
    };

    std::vector<double> estimates;
    if (!blk.lines.empty()) {
        estimates.reserve(blk.lines.size());
        for (std::size_t idx = 0; idx < blk.lines.size(); ++idx) {
            const auto& lm = blk.lines[idx];
            const double h = (measuredInkHeights && idx < measuredInkHeights->size() && (*measuredInkHeights)[idx] >= 6.0)
                ? (*measuredInkHeights)[idx]
                : lm.height;
            if (h >= 6.0 && !lm.text.trimmed().isEmpty())
                estimates.push_back(lineEstimate(lm.text, h));
        }
    }
    if (estimates.empty())
        estimates.push_back(lineEstimate(blk.text, std::max(10.0, blk.avgLineHeight)));

    std::sort(estimates.begin(), estimates.end());
    const double medianPx = estimates[estimates.size() / 2];
    return std::clamp(qRound(medianPx), 10, 72);
}

double measureSafeBgRight(const QImage& base, const QRectF& rect, const QColor& bg, double limitRight) {
    if (base.isNull()) return rect.right();
    const QRect b = base.rect();
    const int startX = std::clamp(qCeil(rect.right()) + 3, b.left(), b.right());
    const int maxX = std::clamp(qFloor(limitRight), startX, b.right());
    const int topY = std::clamp(qFloor(rect.top()), b.top(), b.bottom());
    const int botY = std::clamp(qCeil(rect.bottom()), topY, b.bottom());
    int lastSafe = startX;
    for (int x = startX; x <= maxX; x += 4) {
        bool uniform = true;
        for (int k = 0; k <= 4; ++k) {
            const int y = topY + ((botY - topY) * k) / 4;
            if (manhattanColorDist(base.pixel(x, y), bg) > 45) {
                uniform = false;
                break;
            }
        }
        if (!uniform) break;
        lastSafe = x;
    }
    return std::max(rect.right(), static_cast<double>(lastSafe) - 8.0);
}

double measureSafeBgLeft(const QImage& base, const QRectF& rect, const QColor& bg, double limitLeft) {
    if (base.isNull()) return rect.left();
    const QRect b = base.rect();
    const int startX = std::clamp(qFloor(rect.left()) - 3, b.left(), b.right());
    const int minX = std::clamp(qCeil(limitLeft), b.left(), startX);
    const int topY = std::clamp(qFloor(rect.top()), b.top(), b.bottom());
    const int botY = std::clamp(qCeil(rect.bottom()), topY, b.bottom());
    int lastSafe = startX;
    for (int x = startX; x >= minX; x -= 4) {
        bool uniform = true;
        for (int k = 0; k <= 4; ++k) {
            const int y = topY + ((botY - topY) * k) / 4;
            if (manhattanColorDist(base.pixel(x, y), bg) > 45) {
                uniform = false;
                break;
            }
        }
        if (!uniform) break;
        lastSafe = x;
    }
    return std::min(rect.left(), static_cast<double>(lastSafe) + 8.0);
}

double measureSafeBgBottom(const QImage& base, const QRectF& rect, const QColor& bg, double limitBottom) {
    if (base.isNull()) return rect.bottom();
    const QRect b = base.rect();
    const int startY = std::clamp(qCeil(rect.bottom()) + 3, b.top(), b.bottom());
    const int maxY = std::clamp(qFloor(limitBottom), startY, b.bottom());
    const int leftX = std::clamp(qFloor(rect.left()), b.left(), b.right());
    const int rightX = std::clamp(qCeil(rect.right()), leftX, b.right());
    int lastSafe = startY;
    for (int y = startY; y <= maxY; y += 4) {
        bool uniform = true;
        for (int k = 0; k <= 5; ++k) {
            const int x = leftX + ((rightX - leftX) * k) / 5;
            if (manhattanColorDist(base.pixel(x, y), bg) > 45) {
                uniform = false;
                break;
            }
        }
        if (!uniform) break;
        lastSafe = y;
    }
    return std::max(rect.bottom(), static_cast<double>(lastSafe) - 6.0);
}

struct FittedLines {
    QFont font;
    std::vector<QString> texts;
    std::vector<QRectF> rects;
    double totalHeight = 0;
    double maxLineWidth = 0;
};

FittedLines layoutWrappedText(const QString& text, const QFont& baseFont, int pixelSize, double maxWidth,
                              double preferredLineStep = 0.0) {
    FittedLines out;
    out.font = baseFont;
    out.font.setPixelSize(std::max(9, pixelSize));
    const QFontMetricsF fm(out.font);
    const double naturalHeight = std::max(fm.height(), static_cast<double>(out.font.pixelSize()) * 1.15);
    const double lineAdvance = (preferredLineStep >= naturalHeight * 0.92)
        ? preferredLineStep
        : std::max(fm.lineSpacing(), static_cast<double>(out.font.pixelSize()) * 1.20);
    const double safeWidth = std::max(24.0, maxWidth);

    QTextOption opt;
    opt.setWrapMode(QTextOption::WrapAtWordBoundaryOrAnywhere);

    double y = 0.0;
    const QStringList paragraphs = text.split(QLatin1Char('\n'));
    for (int p = 0; p < paragraphs.size(); ++p) {
        const QString para = paragraphs[p];
        if (para.isEmpty()) {
            y += lineAdvance * 0.55;
            continue;
        }
        QTextLayout layout(para, out.font);
        layout.setTextOption(opt);
        layout.beginLayout();
        for (;;) {
            QTextLine line = layout.createLine();
            if (!line.isValid())
                break;
            line.setLineWidth(safeWidth);
            const QString seg = para.mid(line.textStart(), line.textLength()).trimmed();
            const double w = std::min(safeWidth, std::max(4.0, line.naturalTextWidth()));
            out.texts.push_back(seg);
            out.rects.emplace_back(0.0, y, w, naturalHeight);
            out.maxLineWidth = std::max(out.maxLineWidth, w);
            y += lineAdvance;
        }
        layout.endLayout();
    }
    out.totalHeight = out.rects.empty() ? 0.0 : out.rects.back().bottom();
    return out;
}

} // namespace

LiveTextLayer::LiveTextLayer(QWidget* canvas) : QWidget(canvas) {
    setObjectName("liveTextLayer");
    setAttribute(Qt::WA_TranslucentBackground);
    setFocusPolicy(Qt::StrongFocus);
    setMouseTracking(true);
    setCursor(Qt::ArrowCursor);
    canvas->installEventFilter(this);
    setGeometry(canvas->rect());
    for (const auto& [animation, name] : {std::pair{&m_dimAnimation, "ocrDim"}, {&m_scanAnimation, "ocrScan"},
         {&m_phaseAnimation, "ocrPhase"}, {&m_copyAnimation, "ocrCopy"}, {&m_toastAnimation, "ocrToast"}, {&m_shakeAnimation, "ocrShake"}}) {
        animation->setParent(this); animation->setObjectName(name);
    }

    // Floating Selection Bar (Copy / Translate / Copy all text)
    m_selectionBar = new QFrame(this);
    m_selectionBar->setObjectName("liveTextSelectionBar");
    m_selectionBar->setAttribute(Qt::WA_StyledBackground);
    m_selectionBar->setAttribute(Qt::WA_NoMousePropagation);
    m_selectionBar->setCursor(Qt::ArrowCursor);
    auto* barLayout = new QHBoxLayout(m_selectionBar);
    barLayout->setContentsMargins(6, 5, 6, 5);
    barLayout->setSpacing(6);
    m_copyBtn = new QPushButton(uiText("Copy"), m_selectionBar);
    m_copyBtn->setObjectName("liveTextCopySelection");
    m_copyBtn->setFocusPolicy(Qt::NoFocus);
    m_copyBtn->setCursor(Qt::PointingHandCursor);
    connect(m_copyBtn, &QPushButton::clicked, this, [this] { copySelection(false); });
    m_translateBtn = new QPushButton(uiText("Translate"), m_selectionBar);
    m_translateBtn->setObjectName("liveTextTranslateSelection");
    m_translateBtn->setFocusPolicy(Qt::NoFocus);
    m_translateBtn->setCursor(Qt::PointingHandCursor);
    connect(m_translateBtn, &QPushButton::clicked, this, [this] { translateSelection(); });
    m_copyAllBtn = new QPushButton(uiText("Copy all text"), m_selectionBar);
    m_copyAllBtn->setObjectName("liveTextCopyAll");
    m_copyAllBtn->setFocusPolicy(Qt::NoFocus);
    m_copyAllBtn->setCursor(Qt::PointingHandCursor);
    connect(m_copyAllBtn, &QPushButton::clicked, this, [this] {
        if (isTranslatedView()) copyAllTranslation();
        else copySelection(true);
    });
    barLayout->addWidget(m_copyBtn);
    barLayout->addWidget(m_translateBtn);
    barLayout->addWidget(m_copyAllBtn);
    m_selectionBar->hide();

    // Collapsible Bottom-Right Translation Settings Pill (expands leftward on click)
    m_modeBar = new QFrame(this);
    m_modeBar->setObjectName("liveTextModeBar");
    m_modeBar->setAttribute(Qt::WA_StyledBackground);
    m_modeBar->setAttribute(Qt::WA_NoMousePropagation);
    m_modeBar->setCursor(Qt::ArrowCursor);
    auto* modeLayout = new QHBoxLayout(m_modeBar);
    modeLayout->setContentsMargins(3, 3, 3, 3);
    modeLayout->setSpacing(4);

    m_modeControls = new QWidget(m_modeBar);
    m_modeControls->setObjectName("liveTextModeControls");
    auto* controlsLayout = new QHBoxLayout(m_modeControls);
    controlsLayout->setContentsMargins(4, 1, 2, 1);
    controlsLayout->setSpacing(5);

    m_modeOriginalBtn = new QPushButton(uiText("Original"), m_modeControls);
    m_modeOriginalBtn->setObjectName("liveTextModeOriginal");
    m_modeOriginalBtn->setCheckable(true);
    m_modeOriginalBtn->setChecked(true);
    m_modeOriginalBtn->setFocusPolicy(Qt::NoFocus);
    m_modeOriginalBtn->setCursor(Qt::PointingHandCursor);
    connect(m_modeOriginalBtn, &QPushButton::clicked, this, [this] { setTranslatedView(false); });

    m_modeTranslatedBtn = new QPushButton(uiText("Translated"), m_modeControls);
    m_modeTranslatedBtn->setObjectName("liveTextModeTranslated");
    m_modeTranslatedBtn->setCheckable(true);
    m_modeTranslatedBtn->setFocusPolicy(Qt::NoFocus);
    m_modeTranslatedBtn->setCursor(Qt::PointingHandCursor);
    connect(m_modeTranslatedBtn, &QPushButton::clicked, this, [this] { setTranslatedView(true); });

    m_modeTargetCombo = new QComboBox(m_modeControls);
    m_modeTargetCombo->setObjectName("liveTextModeTarget");
    m_modeTargetCombo->setFocusPolicy(Qt::ClickFocus);
    m_modeTargetCombo->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    connect(m_modeTargetCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (index < 0) return;
        const std::string code = m_modeTargetCombo->itemData(index).toString().toStdString();
        if (code.empty() || code == m_translateTargetLang) return;
        m_translateTargetLang = code;
        syncTargetCombos();
        if (m_translatedView || m_imageTranslateBusy) {
            translateImage();
        }
        if (m_translateCard && m_translateCard->isVisible() && !m_translateInputText.isEmpty()) {
            startSelectionTranslation(m_translateInputText);
        }
    });

    m_modeEngineBtn = new QPushButton(QStringLiteral("Google"), m_modeControls);
    m_modeEngineBtn->setObjectName("liveTextModeEngine");
    m_modeEngineBtn->setFocusPolicy(Qt::NoFocus);
    m_modeEngineBtn->setCursor(Qt::PointingHandCursor);
    m_modeEngineBtn->setToolTip(uiText("Switch between free Google Translate and offline local translation"));
    connect(m_modeEngineBtn, &QPushButton::clicked, this, &LiveTextLayer::toggleTranslateEngine);

    m_modeCopyAllTranslationBtn = new QPushButton(uiText("Copy all translation"), m_modeControls);
    m_modeCopyAllTranslationBtn->setObjectName("liveTextCopyAllTranslation");
    m_modeCopyAllTranslationBtn->setFocusPolicy(Qt::NoFocus);
    m_modeCopyAllTranslationBtn->setCursor(Qt::PointingHandCursor);
    connect(m_modeCopyAllTranslationBtn, &QPushButton::clicked, this, &LiveTextLayer::copyAllTranslation);

    controlsLayout->addWidget(m_modeOriginalBtn);
    controlsLayout->addWidget(m_modeTranslatedBtn);
    controlsLayout->addWidget(m_modeTargetCombo);
    controlsLayout->addWidget(m_modeEngineBtn);
    controlsLayout->addWidget(m_modeCopyAllTranslationBtn);
    m_modeControls->hide();

    m_modeToggleBtn = new QPushButton(m_modeBar);
    m_modeToggleBtn->setObjectName("liveTextModeToggle");
    m_modeToggleBtn->setFocusPolicy(Qt::NoFocus);
    m_modeToggleBtn->setFixedSize(36, 36);
    m_modeToggleBtn->setIconSize(QSize(20, 20));
    m_modeToggleBtn->setCursor(Qt::PointingHandCursor);
    m_modeToggleBtn->setToolTip(uiText("Translation settings"));
    m_modeToggleBtn->setAccessibleName(uiText("Translation settings"));
    connect(m_modeToggleBtn, &QPushButton::clicked, this, [this] {
        setModeBarExpanded(!m_modeBarExpanded);
    });

    modeLayout->addWidget(m_modeControls);
    modeLayout->addWidget(m_modeToggleBtn);
    m_modeBar->hide();

    // Floating Selection Translation Card (Workflow A)
    m_translateCard = new QFrame(this);
    m_translateCard->setObjectName("liveTextTranslateCard");
    m_translateCard->setAttribute(Qt::WA_StyledBackground);
    m_translateCard->setAttribute(Qt::WA_NoMousePropagation);
    m_translateCard->setCursor(Qt::ArrowCursor);
    auto* cardLayout = new QVBoxLayout(m_translateCard);
    cardLayout->setContentsMargins(12, 10, 12, 10);
    cardLayout->setSpacing(8);

    auto* headerRow = new QHBoxLayout;
    headerRow->setContentsMargins(0, 0, 0, 0);
    headerRow->setSpacing(6);
    m_translateSourceCombo = new QComboBox(m_translateCard);
    m_translateSourceCombo->setObjectName("liveTextTranslateSource");
    m_translateSourceCombo->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    connect(m_translateSourceCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (index < 0) return;
        const std::string code = m_translateSourceCombo->itemData(index).toString().toStdString();
        if (code.empty() || code == m_translateSourceLang) return;
        m_translateSourceLang = code;
        if (m_translateCard->isVisible() && !m_translateInputText.isEmpty())
            startSelectionTranslation(m_translateInputText);
    });

    m_translateSwapBtn = new QPushButton(QStringLiteral("⇄"), m_translateCard);
    m_translateSwapBtn->setObjectName("liveTextTranslateSwap");
    m_translateSwapBtn->setFocusPolicy(Qt::NoFocus);
    m_translateSwapBtn->setFixedSize(28, 26);
    m_translateSwapBtn->setCursor(Qt::PointingHandCursor);
    m_translateSwapBtn->setToolTip(uiText("Swap languages"));
    connect(m_translateSwapBtn, &QPushButton::clicked, this, [this] {
        std::string curSrc = m_translateSourceLang == "auto" ? m_lastDetectedSource : m_translateSourceLang;
        std::string curTgt = m_translateTargetLang == "auto" ? m_lastResolvedTarget : m_translateTargetLang;
        if (curSrc.empty() && curTgt.empty()) return;
        if (curSrc.empty()) curSrc = "eng";
        if (curTgt.empty()) curTgt = curSrc == "tur" ? "eng" : "tur";
        m_translateSourceLang = curTgt;
        m_translateTargetLang = curSrc;
        syncTargetCombos();
        if (m_translateCard->isVisible() && !m_translateInputText.isEmpty())
            startSelectionTranslation(m_translateInputText);
    });

    m_translateTargetCombo = new QComboBox(m_translateCard);
    m_translateTargetCombo->setObjectName("liveTextTranslateTarget");
    m_translateTargetCombo->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    connect(m_translateTargetCombo, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int index) {
        if (index < 0) return;
        const std::string code = m_translateTargetCombo->itemData(index).toString().toStdString();
        if (code.empty() || code == m_translateTargetLang) return;
        m_translateTargetLang = code;
        syncTargetCombos();
        if (m_translateCard->isVisible() && !m_translateInputText.isEmpty())
            startSelectionTranslation(m_translateInputText);
    });

    m_translateBadge = new QLabel(m_translateCard);
    m_translateBadge->setObjectName("liveTextTranslateBadge");
    m_translateBadge->setAlignment(Qt::AlignCenter);
    m_translateBadge->setCursor(Qt::PointingHandCursor);
    m_translateBadge->setToolTip(uiText("Switch between free Google Translate and offline local translation"));
    m_translateBadge->installEventFilter(this);

    m_translateCloseBtn = new QPushButton(QStringLiteral("×"), m_translateCard);
    m_translateCloseBtn->setObjectName("liveTextTranslateClose");
    m_translateCloseBtn->setFocusPolicy(Qt::NoFocus);
    m_translateCloseBtn->setFixedSize(24, 24);
    m_translateCloseBtn->setCursor(Qt::PointingHandCursor);
    m_translateCloseBtn->setToolTip(uiText("Close"));
    connect(m_translateCloseBtn, &QPushButton::clicked, this, &LiveTextLayer::closeTranslateCard);

    headerRow->addWidget(m_translateSourceCombo);
    headerRow->addWidget(m_translateSwapBtn);
    headerRow->addWidget(m_translateTargetCombo);
    headerRow->addStretch(1);
    headerRow->addWidget(m_translateCloseBtn);
    cardLayout->addLayout(headerRow);

    m_translateStatusLabel = new QLabel(m_translateCard);
    m_translateStatusLabel->setObjectName("liveTextTranslateStatus");
    m_translateStatusLabel->setWordWrap(true);
    cardLayout->addWidget(m_translateStatusLabel);

    m_translateOutput = new QTextEdit(m_translateCard);
    m_translateOutput->setObjectName("liveTextTranslateOutput");
    m_translateOutput->setReadOnly(true);
    m_translateOutput->setFrameShape(QFrame::NoFrame);
    m_translateOutput->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    m_translateOutput->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    m_translateOutput->setMinimumHeight(44);
    m_translateOutput->setMaximumHeight(210);
    m_translateOutput->installEventFilter(this);
    cardLayout->addWidget(m_translateOutput);

    // Inline Missing-Model Download Panel
    m_installPanel = new QWidget(m_translateCard);
    m_installPanel->setObjectName("liveTextInstallPanel");
    auto* installLayout = new QVBoxLayout(m_installPanel);
    installLayout->setContentsMargins(0, 2, 0, 2);
    installLayout->setSpacing(6);
    m_installPromptLabel = new QLabel(m_installPanel);
    m_installPromptLabel->setObjectName("liveTextInstallPrompt");
    m_installPromptLabel->setWordWrap(true);
    m_installProgress = new QProgressBar(m_installPanel);
    m_installProgress->setObjectName("liveTextInstallProgress");
    m_installProgress->setRange(0, 100);
    m_installProgress->setValue(0);
    m_installProgress->setTextVisible(true);
    m_installProgress->hide();
    m_installDetailLabel = new QLabel(m_installPanel);
    m_installDetailLabel->setObjectName("liveTextInstallDetail");
    m_installDetailLabel->hide();
    auto* installBtnRow = new QHBoxLayout;
    installBtnRow->setContentsMargins(0, 0, 0, 0);
    installBtnRow->setSpacing(6);
    m_downloadModelBtn = new QPushButton(uiText("Download local model"), m_installPanel);
    m_downloadModelBtn->setObjectName("liveTextDownloadModel");
    m_downloadModelBtn->setFocusPolicy(Qt::NoFocus);
    m_downloadModelBtn->setCursor(Qt::PointingHandCursor);
    connect(m_downloadModelBtn, &QPushButton::clicked, this, &LiveTextLayer::startModelInstall);
    m_cancelDownloadBtn = new QPushButton(uiText("Cancel"), m_installPanel);
    m_cancelDownloadBtn->setObjectName("liveTextCancelDownload");
    m_cancelDownloadBtn->setFocusPolicy(Qt::NoFocus);
    m_cancelDownloadBtn->setCursor(Qt::PointingHandCursor);
    m_cancelDownloadBtn->hide();
    connect(m_cancelDownloadBtn, &QPushButton::clicked, this, [this] {
        m_installCancel.store(true);
        if (m_cancelDownloadBtn) m_cancelDownloadBtn->setEnabled(false);
    });
    installBtnRow->addWidget(m_downloadModelBtn);
    installBtnRow->addWidget(m_cancelDownloadBtn);
    installBtnRow->addStretch(1);
    installLayout->addWidget(m_installPromptLabel);
    installLayout->addWidget(m_installProgress);
    installLayout->addWidget(m_installDetailLabel);
    installLayout->addLayout(installBtnRow);
    m_installPanel->hide();
    cardLayout->addWidget(m_installPanel);

    auto* actionRow = new QHBoxLayout;
    actionRow->setContentsMargins(0, 2, 0, 0);
    actionRow->setSpacing(6);
    m_copyTranslationBtn = new QPushButton(uiText("Copy translation"), m_translateCard);
    m_copyTranslationBtn->setObjectName("liveTextCopyTranslation");
    m_copyTranslationBtn->setFocusPolicy(Qt::NoFocus);
    m_copyTranslationBtn->setCursor(Qt::PointingHandCursor);
    connect(m_copyTranslationBtn, &QPushButton::clicked, this, [this] {
        if (m_translateOutputText.isEmpty()) return;
        if (!copyTextToClipboardDetached(m_translateOutputText)) {
            fail(uiText("Could not copy text to the clipboard"));
            return;
        }
        toast(uiText("Translation copied"));
    });
    m_translateImageFromCardBtn = new QPushButton(uiText("Translate image"), m_translateCard);
    m_translateImageFromCardBtn->setObjectName("liveTextTranslateImageFromCard");
    m_translateImageFromCardBtn->setFocusPolicy(Qt::NoFocus);
    m_translateImageFromCardBtn->setCursor(Qt::PointingHandCursor);
    connect(m_translateImageFromCardBtn, &QPushButton::clicked, this, [this] {
        closeTranslateCard();
        setTranslatedView(true);
    });
    actionRow->addWidget(m_copyTranslationBtn);
    actionRow->addWidget(m_translateImageFromCardBtn);
    actionRow->addStretch(1);
    actionRow->addWidget(m_translateBadge);
    cardLayout->addLayout(actionRow);
    m_translateCard->hide();

    populateLanguageCombos();
    styleFloatingControls();
    hide();
}

LiveTextLayer::~LiveTextLayer() {
    cancelJob();
    cancelTranslateJobs(true);
    releaseOcrCache();
    releaseTranslateCache();
}

const LiveTextLayout& LiveTextLayer::activeLayout() const {
    return (m_translatedView && !m_translatedLayout.runs.empty()) ? m_translatedLayout : m_layout;
}

bool LiveTextLayer::reducedMotion() const {
    return qEnvironmentVariableIntValue("QT_ANIMATIONS_DISABLED") == 1 ||
           qEnvironmentVariableIntValue("HYPRCAPTURE_REDUCED_MOTION") == 1;
}

bool LiveTextLayer::fallback() const {
    return (m_config.mode == "text_layer" || m_config.mode == "both") && m_config.engine == "command" && m_config.output == "text";
}

bool LiveTextLayer::copyOnly() const { return (!m_forceInteractive && m_config.mode == "capture") || fallback(); }
bool LiveTextLayer::supportsCopyAll() const { return available() && m_config.mode == "both" && !fallback(); }

QString LiveTextLayer::tooltip() const {
    if (fallback()) return uiText("Copy all text (engine has no text positions)");
    if (copyOnly()) return uiText("Copy all text");
    return uiText("Live text (O)");
}

void LiveTextLayer::configure(const OcrConfig& config, NotificationBackend backend, bool allowed) {
    if (configKey(config) != configKey(m_config) || allowed != m_allowed) {
        stop(); m_cached = false; m_copyAllPending = false; m_forceInteractive = false; m_autoTranslatePending = false;
        m_results = {}; m_layout = {};
        m_translatedView = false; m_translatedPlates.clear(); m_translatedLayout = {}; m_imageTranslateCache.clear();
    }
    m_config = config; m_backend = backend; m_allowed = allowed;
    updateModeBar();
    updateSelectionBar();
    emit stateChanged();
}

void LiveTextLayer::configureTranslate(const TranslateConfig& config) {
    if (translateConfigKey(config) != translateConfigKey(m_translateConfig)) {
        cancelTranslateJobs(false);
        m_imageTranslateCache.clear();
        m_translatedPlates.clear();
        m_translatedLayout = {};
        m_translatedView = false;
        m_translateConfig = config;
        if (config.engine == "google")
            m_cloudEnginePref = "google";
        else if (config.engine == "auto" || config.engine.empty())
            m_cloudEnginePref = "auto";
        m_lastEngineUsed.clear();
        m_translateSourceLang = normalizeTranslateLanguage(config.sourceLanguage, true);
        if (m_translateSourceLang.empty()) m_translateSourceLang = "auto";
        m_translateTargetLang = normalizeTranslateLanguage(config.targetLanguage, true);
        if (m_translateTargetLang.empty()) m_translateTargetLang = "auto";
        syncTargetCombos();
        if (m_translateConfig.mode == "off") {
            closeTranslateCard();
        }
    }
    updateModeBar();
    updateSelectionBar();
    emit stateChanged();
}

void LiveTextLayer::setSource(const QImage& image) {
    if (image.cacheKey() == m_sourceCacheKey && !m_base.isNull()) return;
    stop();
    m_sourceCacheKey = image.cacheKey();
    m_base = image;
    if (!qFuzzyCompare(m_base.devicePixelRatio(), 1.0))
        m_base.setDevicePixelRatio(1.0);
    m_cached = false; m_copyAllPending = false; m_forceInteractive = false; m_autoTranslatePending = false;
    m_results = {}; m_layout = {};
    m_translatedView = false; m_translatedPlates.clear(); m_translatedLayout = {}; m_imageTranslateCache.clear();
    m_modeBarExpanded = false;
}

void LiveTextLayer::setView(const QTransform& transform) {
    const QRect before = imageRect(); m_transform = transform;
    update(before.united(imageRect()));
    updateModeBar();
    updateSelectionBar();
    if (m_translateCard && m_translateCard->isVisible())
        positionTranslateCard();
}

void LiveTextLayer::setReservedRect(const QRect& rect) {
    if (m_reservedRect == rect)
        return;
    m_reservedRect = rect;
    updateModeBar();
    updateSelectionBar();
    if (m_translateCard && m_translateCard->isVisible())
        positionTranslateCard();
}

void LiveTextLayer::setModeBarExpanded(bool expanded) {
    if (m_modeBarExpanded == expanded)
        return;
    m_modeBarExpanded = expanded;
    updateModeBar();
    updateSelectionBar();
    if (m_translateCard && m_translateCard->isVisible())
        positionTranslateCard();
}

QRect LiveTextLayer::imageRect() const {
    return m_transform.mapRect(QRectF(m_base.rect())).toAlignedRect().intersected(rect()).adjusted(-2, -2, 2, 2);
}

QRect LiveTextLayer::statusPillRect(const QString& text) const {
    QFont f = font();
    f.setPixelSize(13);
    f.setWeight(QFont::Medium);
    const QFontMetrics fm(f);
    const int w = std::min(std::max(1, width() - 16), fm.horizontalAdvance(text) + 40);
    const int h = 34;
    const QRect img = imageRect();
    const int cx = img.width() >= w ? img.center().x() : width() / 2;
    const int maxX = std::max(8, width() - w - 8);
    const int x = std::clamp(cx - w / 2, 8, maxX);
    int desiredY = img.isValid() && img.height() > h + 24 ? img.top() + 14 : 14;
    if (m_modeBar && m_modeBar->isVisible() &&
        QRect(x, desiredY, w, h).intersects(m_modeBar->geometry().adjusted(-6, -6, 6, 6))) {
        const int belowMode = m_modeBar->geometry().bottom() + 10;
        const int aboveMode = m_modeBar->geometry().top() - h - 10;
        desiredY = (belowMode + h <= height() - 8) ? belowMode : std::max(8, aboveMode);
    }
    const int maxY = std::max(8, height() - h - 8);
    const int y = std::clamp(desiredY, 8, maxY);
    return QRect(x, y, w, h);
}

void LiveTextLayer::repaintImage() {
    QRect dirty = imageRect();
    if (m_phase == Phase::Scan)
        dirty = dirty.united(statusPillRect(uiText("Reading text...")).adjusted(-4, -4, 4, 4));
    if (m_imageTranslateBusy)
        dirty = dirty.united(statusPillRect(translatingStatusText()).adjusted(-4, -4, 4, 4));
    update(dirty);
}

bool LiveTextLayer::prefersCloudTranslate() const {
    return m_translateConfig.engine.empty() ||
           m_translateConfig.engine == "auto" ||
           m_translateConfig.engine == "google";
}

QString LiveTextLayer::translatingStatusText() const {
    return prefersCloudTranslate() ? uiText("Translating…") : uiText("Translating locally…");
}

void LiveTextLayer::toggleTranslateEngine() {
    if (!m_on || !translateAvailable())
        return;
    if (prefersCloudTranslate()) {
        m_translateConfig.engine = "ctranslate2";
    } else {
        m_translateConfig.engine = m_cloudEnginePref.empty() ? "auto" : m_cloudEnginePref;
    }
    m_lastEngineUsed.clear();
    updateModeBar();
    updateTranslateCardUi();
    if (m_translatedView || m_imageTranslateBusy) {
        translateImage();
    }
    if (m_translateCard && m_translateCard->isVisible() && !m_translateInputText.isEmpty()) {
        startSelectionTranslation(m_translateInputText);
    }
    emit stateChanged();
}

QString LiveTextLayer::languageDisplayName(const std::string& code) const {
    if (code.empty() || code == "auto")
        return uiText("Auto");
    for (const auto& info : supportedTranslateLanguages()) {
        if (info.code == code) {
            const QString translated = uiText(QString::fromStdString(info.englishName));
            return translated.isEmpty() ? QString::fromStdString(info.nativeName) : translated;
        }
    }
    return QString::fromStdString(code);
}

QString LiveTextLayer::engineBadgeText(const std::string& engineUsed) const {
    if (engineUsed == "google") return uiText("Cloud · Google");
    if (engineUsed == "ctranslate2") return uiText("Local · NLLB-200");
    if (engineUsed == "ollama") return uiText("Local · Ollama");
    if (engineUsed == "command") return uiText("Local · CLI");
    if (prefersCloudTranslate()) return uiText("Cloud · Google");
    if (m_translateConfig.engine == "ollama") return uiText("Local · Ollama");
    if (m_translateConfig.engine == "command") return uiText("Local · CLI");
    return uiText("Local · NLLB-200");
}

void LiveTextLayer::populateLanguageCombos() {
    const auto& langs = supportedTranslateLanguages();
    auto fill = [&](QComboBox* combo) {
        if (!combo) return;
        QSignalBlocker blocker(combo);
        combo->clear();
        for (const auto& info : langs) {
            combo->addItem(languageDisplayName(info.code), QString::fromStdString(info.code));
        }
    };
    fill(m_translateSourceCombo);
    fill(m_translateTargetCombo);
    fill(m_modeTargetCombo);
    syncTargetCombos();
    refreshAutoLanguageLabels();
}

void LiveTextLayer::refreshAutoLanguageLabels() {
    auto fitComboWidth = [](QComboBox* combo) {
        if (!combo) return;
        QFont f12 = combo->font();
        f12.setPixelSize(12);
        const int textW = std::max(QFontMetrics(combo->font()).horizontalAdvance(combo->currentText()),
                                   QFontMetrics(f12).horizontalAdvance(combo->currentText()));
        // Account for QSS padding (8+8), dropdown arrow (~24), borders, and breathing room.
        const int desired = std::max(96, textW + 48);
        combo->setMinimumWidth(desired);
        combo->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
        combo->updateGeometry();
    };
    if (m_translateSourceCombo && m_translateSourceCombo->count() > 0) {
        QSignalBlocker blocker(m_translateSourceCombo);
        const QString srcAuto = m_lastDetectedSource.empty()
            ? uiText("Auto")
            : uiText("Auto (%1)").arg(languageDisplayName(m_lastDetectedSource));
        m_translateSourceCombo->setItemText(0, srcAuto);
    }
    const QString tgtAuto = m_lastResolvedTarget.empty()
        ? uiText("Auto")
        : uiText("Auto (%1)").arg(languageDisplayName(m_lastResolvedTarget));
    if (m_translateTargetCombo && m_translateTargetCombo->count() > 0) {
        QSignalBlocker blocker(m_translateTargetCombo);
        m_translateTargetCombo->setItemText(0, tgtAuto);
    }
    if (m_modeTargetCombo && m_modeTargetCombo->count() > 0) {
        QSignalBlocker blocker(m_modeTargetCombo);
        m_modeTargetCombo->setItemText(0, tgtAuto);
    }
    fitComboWidth(m_translateSourceCombo);
    fitComboWidth(m_translateTargetCombo);
    fitComboWidth(m_modeTargetCombo);
}

void LiveTextLayer::syncTargetCombos() {
    auto selectCode = [](QComboBox* combo, const std::string& code) {
        if (!combo) return;
        QSignalBlocker blocker(combo);
        const int idx = combo->findData(QString::fromStdString(code));
        if (idx >= 0) combo->setCurrentIndex(idx);
    };
    selectCode(m_translateSourceCombo, m_translateSourceLang);
    selectCode(m_translateTargetCombo, m_translateTargetLang);
    selectCode(m_modeTargetCombo, m_translateTargetLang);
    refreshAutoLanguageLabels();
}

void LiveTextLayer::retranslateControls() {
    if (m_copyBtn) m_copyBtn->setText(uiText("Copy"));
    if (m_translateBtn) m_translateBtn->setText(uiText("Translate"));
    if (m_copyAllBtn) m_copyAllBtn->setText(isTranslatedView() ? uiText("Copy all translation") : uiText("Copy all text"));
    if (m_modeToggleBtn) {
        m_modeToggleBtn->setToolTip(uiText("Translation settings"));
        m_modeToggleBtn->setAccessibleName(uiText("Translation settings"));
    }
    if (m_modeOriginalBtn) m_modeOriginalBtn->setText(uiText("Original"));
    if (m_modeTranslatedBtn) m_modeTranslatedBtn->setText(uiText("Translated"));
    if (m_modeEngineBtn) {
        m_modeEngineBtn->setText(prefersCloudTranslate() ? QStringLiteral("Google") : uiText("Local"));
        m_modeEngineBtn->setToolTip(uiText("Switch between free Google Translate and offline local translation"));
    }
    if (m_modeCopyAllTranslationBtn) m_modeCopyAllTranslationBtn->setText(uiText("Copy all translation"));
    if (m_translateBadge)
        m_translateBadge->setToolTip(uiText("Switch between free Google Translate and offline local translation"));
    if (m_translateSwapBtn) m_translateSwapBtn->setToolTip(uiText("Swap languages"));
    if (m_translateCloseBtn) m_translateCloseBtn->setToolTip(uiText("Close"));
    if (m_downloadModelBtn) m_downloadModelBtn->setText(uiText("Download local model"));
    if (m_cancelDownloadBtn) m_cancelDownloadBtn->setText(uiText("Cancel"));
    if (m_copyTranslationBtn) m_copyTranslationBtn->setText(uiText("Copy translation"));
    if (m_translateImageFromCardBtn) m_translateImageFromCardBtn->setText(uiText("Translate image"));
    populateLanguageCombos();
    updateTranslateCardUi();
    updateModeBar();
    updateSelectionBar();
}

void LiveTextLayer::styleFloatingControls() {
    const QPalette pal = palette();
    const QColor window = pal.color(QPalette::Window);
    const QColor text = pal.color(QPalette::WindowText);
    QColor accent = pal.color(QPalette::Highlight);
    if (!accent.isValid() || accent.alpha() == 0) accent = QColor("#3daee9");
    const QColor accentText = pal.color(QPalette::HighlightedText);
    const bool dark = window.lightness() < 128;
    const QColor bg = dark ? QColor(24, 30, 38, 242) : QColor(250, 252, 255, 246);
    const QColor border = dark ? QColor(255, 255, 255, 48) : QColor(0, 0, 0, 36);
    const QColor secondaryBg = dark ? QColor(255, 255, 255, 22) : QColor(0, 0, 0, 14);
    const QColor secondaryHover = dark ? QColor(255, 255, 255, 38) : QColor(0, 0, 0, 24);
    const QColor accentHover = accent.lighter(112);

    if (m_selectionBar) {
        m_selectionBar->setStyleSheet(QStringLiteral(
            "QFrame#liveTextSelectionBar { background:%1; border:1px solid %2; border-radius:9px; }"
            "QPushButton#liveTextCopySelection { background:%3; color:%4; border:none; border-radius:6px; padding:5px 12px; font-weight:600; font-size:12px; }"
            "QPushButton#liveTextCopySelection:hover { background:%5; }"
            "QPushButton#liveTextTranslateSelection, QPushButton#liveTextCopyAll { background:%6; color:%7; border:1px solid %2; border-radius:6px; padding:5px 10px; font-size:12px; }"
            "QPushButton#liveTextTranslateSelection:hover, QPushButton#liveTextCopyAll:hover { background:%8; }")
            .arg(bg.name(QColor::HexArgb), border.name(QColor::HexArgb),
                 accent.name(QColor::HexArgb), accentText.name(QColor::HexArgb),
                 accentHover.name(QColor::HexArgb),
                 secondaryBg.name(QColor::HexArgb), text.name(QColor::HexArgb),
                 secondaryHover.name(QColor::HexArgb)));
    }

    // Mode bar & Translate card share an elegant dark glassmorphism look that pops over any screenshot.
    const QString glassBg = QStringLiteral("rgba(20, 25, 33, 242)");
    const QString glassBorder = QStringLiteral("rgba(255, 255, 255, 44)");
    const QString glassSubtle = QStringLiteral("rgba(255, 255, 255, 18)");
    const QString glassHover = QStringLiteral("rgba(255, 255, 255, 34)");
    const QString glassText = QStringLiteral("#f1f5fa");
    const QString glassMuted = QStringLiteral("#9fb0c3");

    if (m_modeBar) {
        m_modeBar->setStyleSheet(QStringLiteral(
            "QFrame#liveTextModeBar { background:%1; border:1px solid %2; border-radius:21px; }"
            "QFrame#liveTextModeBar[expanded=\"true\"] { border-radius:12px; }"
            "QWidget#liveTextModeControls { background:transparent; border:none; }"
            "QPushButton#liveTextModeToggle { background:transparent; border:none; border-radius:18px; padding:0; }"
            "QPushButton#liveTextModeToggle:hover { background:%4; }"
            "QPushButton#liveTextModeToggle[translatedActive=\"true\"] { background:%6; }"
            "QPushButton#liveTextModeToggle[translatedActive=\"true\"]:hover { background:%8; }"
            "QPushButton#liveTextModeToggle[expanded=\"true\"] { background:%3; border-radius:8px; }"
            "QPushButton#liveTextModeToggle[expanded=\"true\"]:hover { background:%4; }"
            "QPushButton#liveTextModeOriginal, QPushButton#liveTextModeTranslated { background:transparent; color:%5; border:none; border-radius:6px; padding:4px 11px; font-size:12px; font-weight:500; }"
            "QPushButton#liveTextModeOriginal:hover, QPushButton#liveTextModeTranslated:hover { background:%4; }"
            "QPushButton#liveTextModeOriginal:checked, QPushButton#liveTextModeTranslated:checked { background:%6; color:%7; font-weight:600; }"
            "QComboBox#liveTextModeTarget { background:%3; color:%5; border:1px solid %2; border-radius:6px; padding:3px 8px; font-size:12px; min-width:84px; }"
            "QComboBox#liveTextModeTarget QAbstractItemView { background:#181e27; color:%5; selection-background-color:%6; selection-color:%7; border:1px solid %2; }"
            "QPushButton#liveTextModeEngine { background:%3; color:#cbd5e1; border:1px solid %2; border-radius:6px; padding:4px 9px; font-size:12px; font-weight:600; }"
            "QPushButton#liveTextModeEngine:hover { background:%4; }"
            "QPushButton#liveTextModeEngine[cloudActive=\"true\"] { background:rgba(61, 174, 233, 38); color:#8bd5ff; border:1px solid rgba(61, 174, 233, 95); }"
            "QPushButton#liveTextModeEngine[cloudActive=\"true\"]:hover { background:rgba(61, 174, 233, 60); }"
            "QPushButton#liveTextCopyAllTranslation { background:%3; color:%5; border:1px solid %2; border-radius:6px; padding:4px 10px; font-size:12px; }"
            "QPushButton#liveTextCopyAllTranslation:hover { background:%4; }")
            .arg(glassBg, glassBorder, glassSubtle, glassHover, glassText,
                 accent.name(QColor::HexArgb), accentText.name(QColor::HexArgb),
                 accentHover.name(QColor::HexArgb)));
    }

    if (m_translateCard) {
        m_translateCard->setStyleSheet(QStringLiteral(
            "QFrame#liveTextTranslateCard { background:%1; border:1px solid %2; border-radius:12px; }"
            "QComboBox#liveTextTranslateSource, QComboBox#liveTextTranslateTarget { background:%3; color:%5; border:1px solid %2; border-radius:6px; padding:3px 8px; font-size:12px; }"
            "QComboBox#liveTextTranslateSource QAbstractItemView, QComboBox#liveTextTranslateTarget QAbstractItemView { background:#181e27; color:%5; selection-background-color:%7; selection-color:%8; border:1px solid %2; }"
            "QPushButton#liveTextTranslateSwap, QPushButton#liveTextTranslateClose { background:%3; color:%5; border:1px solid %2; border-radius:6px; font-size:13px; padding:0; }"
            "QPushButton#liveTextTranslateSwap:hover, QPushButton#liveTextTranslateClose:hover { background:%4; }"
            "QLabel#liveTextTranslateBadge { background:rgba(255, 255, 255, 20); color:#cbd5e1; border:1px solid rgba(255, 255, 255, 44); border-radius:6px; padding:2px 7px; font-size:11px; font-weight:600; }"
            "QLabel#liveTextTranslateBadge:hover { background:rgba(255, 255, 255, 34); }"
            "QLabel#liveTextTranslateBadge[cloudActive=\"true\"] { background:rgba(61, 174, 233, 38); color:#8bd5ff; border:1px solid rgba(61, 174, 233, 95); }"
            "QLabel#liveTextTranslateBadge[cloudActive=\"true\"]:hover { background:rgba(61, 174, 233, 60); }"
            "QLabel#liveTextTranslateStatus { color:%6; font-size:12px; }"
            "QLabel#liveTextInstallPrompt { color:%5; font-size:12px; }"
            "QLabel#liveTextInstallDetail { color:%6; font-size:11px; }"
            "QTextEdit#liveTextTranslateOutput { background:rgba(255, 255, 255, 10); color:%5; border:1px solid rgba(255, 255, 255, 22); border-radius:8px; padding:6px 8px; font-size:13px; selection-background-color:%7; selection-color:%8; }"
            "QProgressBar#liveTextInstallProgress { background:rgba(255, 255, 255, 18); color:%5; border:1px solid %2; border-radius:6px; text-align:center; height:18px; font-size:11px; }"
            "QProgressBar#liveTextInstallProgress::chunk { background:%7; border-radius:5px; }"
            "QPushButton#liveTextCopyTranslation, QPushButton#liveTextDownloadModel { background:%7; color:%8; border:none; border-radius:7px; padding:6px 13px; font-weight:600; font-size:12px; }"
            "QPushButton#liveTextCopyTranslation:hover, QPushButton#liveTextDownloadModel:hover { background:%9; }"
            "QPushButton#liveTextCopyTranslation:disabled, QPushButton#liveTextDownloadModel:disabled { background:rgba(255, 255, 255, 24); color:%6; }"
            "QPushButton#liveTextTranslateImageFromCard, QPushButton#liveTextCancelDownload { background:%3; color:%5; border:1px solid %2; border-radius:7px; padding:6px 11px; font-size:12px; }"
            "QPushButton#liveTextTranslateImageFromCard:hover, QPushButton#liveTextCancelDownload:hover { background:%4; }")
            .arg(glassBg, glassBorder, glassSubtle, glassHover, glassText, glassMuted,
                 accent.name(QColor::HexArgb), accentText.name(QColor::HexArgb),
                 accentHover.name(QColor::HexArgb)));
    }
}

void LiveTextLayer::updateModeBar() {
    if (!m_modeBar) return;
    const bool showBar = m_on && !m_busy && !copyOnly() && !m_layout.runs.empty() && translateAvailable();
    if (!showBar) {
        m_modeBar->hide();
        return;
    }
    if (m_modeOriginalBtn) {
        m_modeOriginalBtn->setText(uiText("Original"));
        m_modeOriginalBtn->setChecked(!m_translatedView);
    }
    if (m_modeTranslatedBtn) {
        m_modeTranslatedBtn->setText(uiText("Translated"));
        m_modeTranslatedBtn->setChecked(m_translatedView);
    }
    if (m_modeEngineBtn) {
        const bool cloud = prefersCloudTranslate();
        m_modeEngineBtn->setText(cloud ? QStringLiteral("Google") : uiText("Local"));
        m_modeEngineBtn->setToolTip(uiText("Switch between free Google Translate and offline local translation"));
        m_modeEngineBtn->setProperty("cloudActive", cloud);
        m_modeEngineBtn->style()->unpolish(m_modeEngineBtn);
        m_modeEngineBtn->style()->polish(m_modeEngineBtn);
    }
    if (m_modeCopyAllTranslationBtn) {
        m_modeCopyAllTranslationBtn->setText(uiText("Copy all translation"));
        m_modeCopyAllTranslationBtn->setVisible(m_translatedView && !m_translatedPlates.empty());
    }
    refreshAutoLanguageLabels();

    if (m_modeControls)
        m_modeControls->setVisible(m_modeBarExpanded);

    const bool activeTranslated = isTranslatedView();
    const QColor iconColor = (activeTranslated && !m_modeBarExpanded)
        ? palette().color(QPalette::HighlightedText)
        : QColor("#f1f5fa");
    if (m_modeToggleBtn) {
        m_modeToggleBtn->setIcon(m_modeBarExpanded ? closeSymbolIcon(iconColor) : translateSymbolIcon(iconColor));
        m_modeToggleBtn->setProperty("expanded", m_modeBarExpanded);
        m_modeToggleBtn->setProperty("translatedActive", activeTranslated);
        m_modeToggleBtn->style()->unpolish(m_modeToggleBtn);
        m_modeToggleBtn->style()->polish(m_modeToggleBtn);
    }
    m_modeBar->setProperty("expanded", m_modeBarExpanded);
    m_modeBar->style()->unpolish(m_modeBar);
    m_modeBar->style()->polish(m_modeBar);

    if (auto* lay = qobject_cast<QHBoxLayout*>(m_modeBar->layout())) {
        if (m_modeBarExpanded) {
            lay->setContentsMargins(6, 4, 4, 4);
            lay->setSpacing(5);
        } else {
            lay->setContentsMargins(3, 3, 3, 3);
            lay->setSpacing(0);
        }
        lay->activate();
    }
    m_modeBar->adjustSize();

    const QRect bounds = rect().adjusted(10, 10, -10, -10);
    if (bounds.width() < 20 || bounds.height() < 20) {
        m_modeBar->hide();
        return;
    }

    const QSize sz = m_modeBar->sizeHint().boundedTo(bounds.size());
    const int maxX = std::max(bounds.left(), bounds.right() - sz.width() + 1);
    const int maxY = std::max(bounds.top(), bounds.bottom() - sz.height() + 1);
    const auto clampX = [&](int x) { return std::clamp(x, bounds.left(), maxX); };
    const auto clampY = [&](int y) { return std::clamp(y, bounds.top(), maxY); };

    // Anchor at the bottom-right corner and expand leftward without moving the toggle button.
    // Check expanded footprint against AnnotationEditor's floating toolbar so toggling never jumps or collides.
    const QRect reserved = m_reservedRect.isValid() ? m_reservedRect.adjusted(-6, -6, 6, 6) : QRect{};
    int expandedW = sz.width();
    if (!m_modeBarExpanded && m_modeControls) {
        const int controlsHint = m_modeControls->sizeHint().width();
        expandedW = std::min(bounds.width(), std::max(sz.width(), controlsHint + 54));
    }

    const int bottomY = bounds.bottom() - sz.height() + 1;
    const QRect bottomRightStrip(std::max(bounds.left(), bounds.right() - expandedW + 1),
                                 bottomY,
                                 std::min(expandedW, bounds.width()),
                                 sz.height());

    int x = maxX;
    int y = bottomY;
    if (reserved.isValid() && bottomRightStrip.intersects(reserved)) {
        const int aboveToolbarY = reserved.top() - 4 - sz.height();
        const int belowToolbarY = reserved.bottom() + 4;
        if (aboveToolbarY >= bounds.top()) {
            y = aboveToolbarY;
        } else if (belowToolbarY + sz.height() - 1 <= bounds.bottom()) {
            y = belowToolbarY;
        } else {
            // Very constrained height: place beside the toolbar on the left if possible.
            x = clampX(reserved.left() - sz.width() - 4);
            y = clampY(bottomY);
        }
    }

    QRect chosen(clampX(x), clampY(y), sz.width(), sz.height());
    if (reserved.isValid() && chosen.intersects(reserved)) {
        const int aboveToolbarY = reserved.top() - 4 - sz.height();
        const int belowToolbarY = reserved.bottom() + 4;
        if (aboveToolbarY >= bounds.top())
            chosen.moveTop(aboveToolbarY);
        else if (belowToolbarY + sz.height() - 1 <= bounds.bottom())
            chosen.moveTop(belowToolbarY);
        else if (reserved.left() - sz.width() - 4 >= bounds.left())
            chosen.moveLeft(reserved.left() - sz.width() - 4);
    }

    m_modeBar->setGeometry(chosen);
    m_modeBar->show();
    m_modeBar->raise();
    if (m_translateCard && m_translateCard->isVisible())
        m_translateCard->raise();
}

void LiveTextLayer::updateSelectionBar() {
    if (!m_selectionBar) return;
    if (!m_on || m_busy || m_selecting || copyOnly() || selectedText().isEmpty()) {
        m_selectionBar->hide();
        return;
    }
    const QPainterPath selPath = m_transform.map(activeLayout().selection(m_anchor, m_caret));
    if (selPath.isEmpty()) {
        m_selectionBar->hide();
        return;
    }
    m_copyBtn->setText(uiText("Copy"));
    if (m_translateBtn) {
        m_translateBtn->setText(uiText("Translate"));
        m_translateBtn->setVisible(translateAvailable());
    }
    m_copyAllBtn->setText(isTranslatedView() ? uiText("Copy all translation") : uiText("Copy all text"));
    m_selectionBar->adjustSize();
    const QSize barSize = m_selectionBar->sizeHint();
    const QRectF selRect = selPath.boundingRect();
    const QRect bounds = rect().adjusted(8, 8, -8, -8);
    if (bounds.width() < 20 || bounds.height() < 20) {
        m_selectionBar->hide();
        return;
    }
    const int maxX = std::max(bounds.left(), bounds.right() - barSize.width() + 1);
    const int maxY = std::max(bounds.top(), bounds.bottom() - barSize.height() + 1);
    const auto clampX = [&](int x) { return std::clamp(x, bounds.left(), maxX); };
    const auto clampY = [&](int y) { return std::clamp(y, bounds.top(), maxY); };

    const QRect selBox = selRect.toAlignedRect();
    const QRect modeRect = (m_modeBar && m_modeBar->isVisible()) ? m_modeBar->geometry().adjusted(-4, -4, 4, 4) : QRect{};
    const QRect reservedRect = m_reservedRect.isValid() ? m_reservedRect.adjusted(-4, -4, 4, 4) : QRect{};
    auto overlap = [](const QRect& a, const QRect& b) -> qint64 {
        if (!a.isValid() || !b.isValid()) return 0;
        const QRect inter = a.intersected(b);
        return inter.isEmpty() ? 0 : static_cast<qint64>(inter.width()) * inter.height();
    };

    constexpr int gap = 8;
    const int cx = clampX(qRound(selRect.center().x() - barSize.width() / 2.0));
    std::vector<QRect> candidates;
    candidates.emplace_back(cx, clampY(qRound(selRect.top()) - barSize.height() - gap), barSize.width(), barSize.height());
    candidates.emplace_back(cx, clampY(qRound(selRect.bottom()) + gap), barSize.width(), barSize.height());
    candidates.emplace_back(clampX(qRound(selRect.right()) + gap), clampY(qRound(selRect.top())), barSize.width(), barSize.height());
    candidates.emplace_back(clampX(qRound(selRect.left()) - barSize.width() - gap), clampY(qRound(selRect.top())), barSize.width(), barSize.height());
    if (modeRect.isValid()) {
        candidates.emplace_back(cx, clampY(modeRect.top() - barSize.height() - 4), barSize.width(), barSize.height());
        candidates.emplace_back(cx, clampY(modeRect.bottom() + 4), barSize.width(), barSize.height());
    }

    QRect best = candidates.front();
    auto score = [&](const QRect& r, std::size_t idx) {
        const qint64 uiHit = overlap(r, modeRect) + overlap(r, reservedRect);
        const qint64 selHit = overlap(r, selBox);
        return std::tuple<qint64, qint64, std::size_t>(uiHit, selHit, idx);
    };
    auto bestScore = score(best, 0);
    for (std::size_t i = 1; i < candidates.size(); ++i) {
        const auto sc = score(candidates[i], i);
        if (sc < bestScore) {
            bestScore = sc;
            best = candidates[i];
        }
    }
    m_selectionBar->setGeometry(best);
    m_selectionBar->show();
    m_selectionBar->raise();
    if (m_translateCard && m_translateCard->isVisible())
        m_translateCard->raise();
}

void LiveTextLayer::positionTranslateCard() {
    if (!m_translateCard || !m_translateCard->isVisible()) return;
    const QRect bounds = rect().adjusted(10, 10, -10, -10);
    if (bounds.width() < 120 || bounds.height() < 80) return;

    refreshAutoLanguageLabels();
    if (m_translateBadge) m_translateBadge->adjustSize();
    if (m_translateCard->layout()) m_translateCard->layout()->activate();

    const auto comboWidth = [](const QComboBox* combo) {
        return combo ? std::max(combo->minimumWidth(), combo->sizeHint().width()) : 120;
    };
    const int minHeaderW =
        comboWidth(m_translateSourceCombo) +
        (m_translateSwapBtn ? m_translateSwapBtn->sizeHint().width() : 28) +
        comboWidth(m_translateTargetCombo) +
        (m_translateCloseBtn ? m_translateCloseBtn->sizeHint().width() : 24) + 56;
    const int minFooterW =
        (m_copyTranslationBtn ? m_copyTranslationBtn->sizeHint().width() : 120) +
        (m_translateImageFromCardBtn && !m_translateImageFromCardBtn->isHidden() ? m_translateImageFromCardBtn->sizeHint().width() : 0) +
        (m_translateBadge ? m_translateBadge->sizeHint().width() : 110) + 56;
    const int maxCardW = std::max(260, std::min(580, bounds.width()));
    const int desiredW = std::max({460, minHeaderW, minFooterW});
    const int cardW = std::clamp(desiredW, std::min(300, maxCardW), maxCardW);
    m_translateCard->setFixedWidth(cardW);
    if (m_translateOutput && m_translateOutput->isVisible()) {
        m_translateOutput->document()->setTextWidth(std::max(100, cardW - 42));
        const int docH = qCeil(m_translateOutput->document()->size().height()) + 16;
        m_translateOutput->setFixedHeight(std::clamp(docH, 48, 210));
    }
    if (m_translateCard->layout()) m_translateCard->layout()->activate();
    m_translateCard->adjustSize();
    const QSize sz = m_translateCard->sizeHint().boundedTo(bounds.size());

    QRectF anchor = m_translateAnchorRect;
    if (!anchor.isValid() || anchor.isEmpty()) {
        const QPainterPath selPath = m_transform.map(activeLayout().selection(m_anchor, m_caret));
        anchor = !selPath.isEmpty() ? selPath.boundingRect() : QRectF(imageRect().center(), QSizeF(2, 2));
    }

    const int maxX = std::max(bounds.left(), bounds.right() - sz.width() + 1);
    const int maxY = std::max(bounds.top(), bounds.bottom() - sz.height() + 1);
    const auto clampX = [&](int x) { return std::clamp(x, bounds.left(), maxX); };
    const auto clampY = [&](int y) { return std::clamp(y, bounds.top(), maxY); };

    const QRect anchorBox = anchor.toAlignedRect();
    const QRect modeRect = (m_modeBar && m_modeBar->isVisible()) ? m_modeBar->geometry().adjusted(-6, -6, 6, 6) : QRect{};
    const QRect reservedRect = m_reservedRect.isValid() ? m_reservedRect.adjusted(-6, -6, 6, 6) : QRect{};
    auto overlap = [](const QRect& a, const QRect& b) -> qint64 {
        if (!a.isValid() || !b.isValid()) return 0;
        const QRect inter = a.intersected(b);
        return inter.isEmpty() ? 0 : static_cast<qint64>(inter.width()) * inter.height();
    };

    constexpr int gap = 10;
    const int cx = clampX(qRound(anchor.center().x() - sz.width() / 2.0));
    std::vector<QRect> candidates;
    candidates.emplace_back(cx, clampY(qRound(anchor.bottom()) + gap), sz.width(), sz.height());
    candidates.emplace_back(cx, clampY(qRound(anchor.top()) - sz.height() - gap), sz.width(), sz.height());
    if (qRound(anchor.right()) + gap + sz.width() <= bounds.right() + 1)
        candidates.emplace_back(qRound(anchor.right()) + gap, clampY(qRound(anchor.top())), sz.width(), sz.height());
    if (qRound(anchor.left()) - gap - sz.width() >= bounds.left())
        candidates.emplace_back(qRound(anchor.left()) - gap - sz.width(), clampY(qRound(anchor.top())), sz.width(), sz.height());
    if (modeRect.isValid()) {
        candidates.emplace_back(cx, clampY(modeRect.top() - sz.height() - 4), sz.width(), sz.height());
        candidates.emplace_back(cx, clampY(modeRect.bottom() + 4), sz.width(), sz.height());
    }
    if (reservedRect.isValid()) {
        candidates.emplace_back(cx, clampY(reservedRect.top() - sz.height() - 4), sz.width(), sz.height());
    }

    QRect best = candidates.front();
    auto score = [&](const QRect& r, std::size_t idx) {
        const qint64 uiHit = overlap(r, modeRect) + overlap(r, reservedRect);
        const qint64 anchorHit = overlap(r, anchorBox);
        return std::tuple<qint64, qint64, std::size_t>(uiHit, anchorHit, idx);
    };
    auto bestScore = score(best, 0);
    for (std::size_t i = 1; i < candidates.size(); ++i) {
        const auto sc = score(candidates[i], i);
        if (sc < bestScore) {
            bestScore = sc;
            best = candidates[i];
        }
    }

    m_translateCard->setGeometry(best);
    m_translateCard->raise();
}

void LiveTextLayer::updateTranslateCardUi() {
    if (!m_translateCard) return;
    refreshAutoLanguageLabels();
    if (m_translateBadge) {
        const bool badgeCloud = (m_lastEngineUsed == "google") ||
                                (m_lastEngineUsed.empty() && prefersCloudTranslate());
        m_translateBadge->setText(engineBadgeText(m_lastEngineUsed));
        m_translateBadge->setToolTip(uiText("Switch between free Google Translate and offline local translation"));
        m_translateBadge->setProperty("cloudActive", badgeCloud);
        m_translateBadge->style()->unpolish(m_translateBadge);
        m_translateBadge->style()->polish(m_translateBadge);
    }

    const bool showInstall = m_translateModelMissing || m_installBusy;
    if (m_installPanel) m_installPanel->setVisible(showInstall);
    if (showInstall) {
        const auto status = queryTranslateStatus(m_translateConfig);
        const std::uint64_t mb = status.downloadBytes > 0 ? std::max<std::uint64_t>(1, status.downloadBytes / (1024ULL * 1024ULL)) : 620ULL;
        if (m_installPromptLabel)
            m_installPromptLabel->setText(uiText("Local translation model is not installed yet (~%1 MB, SHA-256 verified)").arg(static_cast<qulonglong>(mb)));
        if (m_downloadModelBtn) {
            m_downloadModelBtn->setVisible(!m_installBusy);
            m_downloadModelBtn->setEnabled(!m_installBusy);
        }
        if (m_cancelDownloadBtn) {
            m_cancelDownloadBtn->setVisible(m_installBusy);
            m_cancelDownloadBtn->setEnabled(m_installBusy && !m_installCancel.load());
        }
        if (m_installProgress) m_installProgress->setVisible(m_installBusy);
        if (m_installDetailLabel) m_installDetailLabel->setVisible(m_installBusy);
    }

    if (m_translateBusy && !showInstall) {
        m_translateStatusLabel->setText(translatingStatusText());
        m_translateStatusLabel->setStyleSheet(QString());
        m_translateStatusLabel->show();
        m_translateOutput->hide();
    } else if (!m_translateError.isEmpty() && !showInstall) {
        m_translateStatusLabel->setText(m_translateError);
        m_translateStatusLabel->setStyleSheet(QStringLiteral("color: #ff8a80; font-size: 12px;"));
        m_translateStatusLabel->show();
        m_translateOutput->setVisible(!m_translateOutputText.isEmpty());
    } else if (showInstall) {
        if (!m_translateError.isEmpty() && !m_installBusy) {
            m_translateStatusLabel->setText(m_translateError);
            m_translateStatusLabel->setStyleSheet(QStringLiteral("color: #ff8a80; font-size: 12px;"));
            m_translateStatusLabel->show();
        } else {
            m_translateStatusLabel->hide();
        }
        m_translateOutput->hide();
    } else {
        m_translateStatusLabel->hide();
        m_translateOutput->setPlainText(m_translateOutputText);
        m_translateOutput->setVisible(!m_translateOutputText.isEmpty());
    }

    if (m_copyTranslationBtn)
        m_copyTranslationBtn->setEnabled(!m_translateBusy && !showInstall && !m_translateOutputText.isEmpty());
    if (m_translateImageFromCardBtn)
        m_translateImageFromCardBtn->setVisible(!m_layout.blocks.empty());

    if (m_translateCard->isVisible())
        positionTranslateCard();
}

int LiveTextLayer::runIndexAt(QPointF imagePoint) const {
    const auto& layout = activeLayout();
    for (int i = 0; i < static_cast<int>(layout.runs.size()); ++i) {
        if (layout.runs[static_cast<std::size_t>(i)].area.contains(imagePoint))
            return i;
    }
    return -1;
}

void LiveTextLayer::animate(QVariantAnimation& animation, int duration, QEasingCurve::Type easing,
                            std::function<void(qreal)> frame, std::function<void()> finished) {
    animation.stop(); animation.disconnect(this);
    if (reducedMotion() || duration == 0) { frame(1); if (finished) finished(); return; }
    animation.setStartValue(0.0); animation.setEndValue(1.0); animation.setDuration(duration); animation.setEasingCurve(easing);
    connect(&animation, &QVariantAnimation::valueChanged, this, [frame](const QVariant& value) { frame(value.toReal()); });
    if (finished) connect(&animation, &QVariantAnimation::finished, this, std::move(finished));
    animation.start();
}

void LiveTextLayer::toggle() {
    if (!available() || m_base.isNull()) return;
    if (m_on || m_busy) { turnOff(); return; }
    if (parentWidget()) setGeometry(parentWidget()->rect());
    m_forceInteractive = false;
    m_autoTranslatePending = false;
    m_on = true; m_opacity = 1; m_anchor = m_caret = m_hoveredRun = -1;
    m_dragPending = false;
    if (m_selectionBar) m_selectionBar->hide();
    if (m_translateCard) m_translateCard->hide();
    setAttribute(Qt::WA_TransparentForMouseEvents, false);
    show(); raise(); setFocus(Qt::ShortcutFocusReason);
    emit stateChanged();
    const qreal targetDim = copyOnly() ? .15 : .22;
    const qreal startDim = m_dim;
    animate(m_dimAnimation, timing.dim, QEasingCurve::OutCubic, [this, startDim, targetDim](qreal t) { m_dim = startDim + (targetDim - startDim) * t; repaintImage(); });
    if (m_cached && !copyOnly()) {
        m_phase = Phase::Idle; m_reveal = 1; repaintImage(); updateModeBar(); updateSelectionBar();
        return;
    }
    m_phase = Phase::Scan; m_reveal = 0; m_busy = true; m_pendingReveal = false;
    finishScan(); startJob();
    emit stateChanged();
}

void LiveTextLayer::activateSelection() {
    if (!available() || m_base.isNull()) return;
    if (parentWidget()) setGeometry(parentWidget()->rect());
    m_forceInteractive = !fallback();
    m_copyAllPending = false;
    if (m_on && !m_busy) {
        setAttribute(Qt::WA_TransparentForMouseEvents, false);
        show(); raise(); setFocus(Qt::ShortcutFocusReason);
        repaintImage(); updateModeBar(); updateSelectionBar();
        return;
    }
    if (m_busy) {
        show(); raise(); setFocus(Qt::ShortcutFocusReason);
        return;
    }
    m_on = true; m_opacity = 1; m_anchor = m_caret = m_hoveredRun = -1;
    m_dragPending = false;
    if (m_selectionBar) m_selectionBar->hide();
    if (m_translateCard) m_translateCard->hide();
    setAttribute(Qt::WA_TransparentForMouseEvents, false);
    show(); raise(); setFocus(Qt::ShortcutFocusReason);
    emit stateChanged();
    const qreal targetDim = copyOnly() ? .15 : .22;
    const qreal startDim = m_dim;
    animate(m_dimAnimation, timing.dim, QEasingCurve::OutCubic, [this, startDim, targetDim](qreal t) { m_dim = startDim + (targetDim - startDim) * t; repaintImage(); });
    if (m_cached && !copyOnly()) {
        m_phase = Phase::Idle; m_reveal = 1; repaintImage(); updateModeBar(); updateSelectionBar();
        return;
    }
    m_phase = Phase::Scan; m_reveal = 0; m_busy = true; m_pendingReveal = false;
    finishScan(); startJob();
    emit stateChanged();
}

void LiveTextLayer::activateTranslate() {
    if (!available() || !translateAvailable() || m_base.isNull()) return;
    if (m_on && !m_busy && m_cached && !m_layout.blocks.empty()) {
        setTranslatedView(!m_translatedView);
        return;
    }
    m_autoTranslatePending = true;
    activateSelection();
    if (m_cached && !m_busy && !m_layout.blocks.empty()) {
        m_autoTranslatePending = false;
        translateImage();
    }
}

void LiveTextLayer::cancelJob() {
    ++m_generation;
    if (m_worker.joinable()) { m_worker.request_stop(); m_worker.join(); }
    m_busy = false;
}

void LiveTextLayer::cancelTranslateJobs(bool includeInstall) {
    ++m_translateGen;
    m_translateCancel.store(true);
    if (m_translateWorker.joinable()) m_translateWorker.join();
    m_translateCancel.store(false);
    m_translateBusy = false;

    ++m_imageTranslateGen;
    m_imageTranslateCancel.store(true);
    if (m_imageTranslateWorker.joinable()) m_imageTranslateWorker.join();
    m_imageTranslateCancel.store(false);
    m_imageTranslateBusy = false;

    if (includeInstall) {
        m_installCancel.store(true);
        if (m_installWorker.joinable()) m_installWorker.join();
        m_installCancel.store(false);
        m_installBusy = false;
    }
}

void LiveTextLayer::turnOff(bool instant) {
    cancelJob();
    cancelTranslateJobs(false);
    m_pendingReveal = false; m_copyAllPending = false; m_forceInteractive = false;
    m_autoTranslatePending = false; m_translatedView = false;
    m_selecting = false; m_dragPending = false; m_hoveredRun = -1; m_clickClock.invalidate();
    m_modeBarExpanded = false;
    if (m_selectionBar) m_selectionBar->hide();
    if (m_modeBar) m_modeBar->hide();
    if (m_translateCard) m_translateCard->hide();
    m_scanAnimation.stop(); m_phaseAnimation.stop(); m_copyAnimation.stop(); m_dimAnimation.stop();
    update();
    emit iconShake(0);
    if (!m_on && m_phase == Phase::Idle) return;
    m_phase = Phase::Fade;
    const qreal from = m_opacity;
    animate(m_phaseAnimation, instant ? 0 : timing.off, QEasingCurve::OutCubic,
        [this, from](qreal t) { m_opacity = from * (1 - t); repaintImage(); }, [this] {
            m_on = false; m_phase = Phase::Idle; m_dim = 0; m_opacity = 1;
            m_anchor = m_caret = m_hoveredRun = -1;
            if (m_selectionBar) m_selectionBar->hide();
            if (m_modeBar) m_modeBar->hide();
            if (m_translateCard) m_translateCard->hide();
            setAttribute(Qt::WA_TransparentForMouseEvents);
            setCursor(Qt::ArrowCursor); emit stateChanged();
            if (m_toast.isEmpty()) hide(); else repaintImage();
        });
}

void LiveTextLayer::stop() {
    cancelTranslateJobs(true);
    turnOff(true);
    m_toastAnimation.stop(); m_shakeAnimation.stop(); m_toast.clear();
    hide(); emit iconShake(0);
}

void LiveTextLayer::startJob() {
    cancelJob(); m_busy = true;
    const auto generation = m_generation;
    const auto base = m_base; const auto config = m_config;
    m_worker = std::jthread([this, base, config, generation](std::stop_token stop) {
        OcrResponse response;
        const QString path = runtimeFile("ocr", ".png");
        const auto cleanup = qScopeGuard([&] { if (!path.isEmpty()) QFile::remove(path); });
        if (stop.stop_requested()) return;
        const QImage sdr = isHdrImage(base) ? hdrToSdr(base) : base;
        if (path.isEmpty() || !savePrivatePng(sdr, path)) response.error = "Could not write OCR image";
        else {
            response = runOcrEngine(QFile::encodeName(path).toStdString(), config, stop);
            if (!stop.stop_requested() && response) {
                const QImage pixels = sdr.convertToFormat(QImage::Format_RGBA8888);
                refineOcrWordBoxes({pixels.constBits(), pixels.width(), pixels.height(),
                                   std::size_t(pixels.bytesPerLine()), OcrPixelFormat::Rgba8}, response);
            }
        }
        // Delete before publishing, including on cancellation and parser failure.
        if (!path.isEmpty()) QFile::remove(path);
        if (stop.stop_requested()) return;
        QMetaObject::invokeMethod(this, [this, generation, response = std::move(response)]() mutable {
            receive(generation, std::move(response));
        }, Qt::QueuedConnection);
    });
}

void LiveTextLayer::receive(quint64 generation, OcrResponse response) {
    if (generation != m_generation || !m_on) return;
    m_busy = false;
    if (!response) { fail(ocrErrorText(response.error)); return; }
    if (!response.warning.empty()) qWarning("%s", response.warning.c_str());
    m_results = std::move(response); m_layout.setResults(m_results.results);
    if (m_layout.text.trimmed().isEmpty()) {
        m_autoTranslatePending = false;
        turnOff(); shake(); toast(uiText("No text found")); emit recognized(); return;
    }
    if (!copyOnly() && !m_copyAllPending && !ocrSupportsTextLayer(m_results.results)) {
        m_autoTranslatePending = false;
        fail(uiText("Text layer needs an engine with text positions")); return;
    }
    m_cached = true;
    m_scanAnimation.stop();
    update();
    reveal();
    updateModeBar();
    emit stateChanged(); emit recognized();
    if (std::exchange(m_autoTranslatePending, false) && translateAvailable() && !copyOnly()) {
        translateImage();
    }
}

void LiveTextLayer::finishScan() {
    if (!m_on || m_phase != Phase::Scan) return;
    if (m_pendingReveal) { reveal(); return; }
    if (reducedMotion()) { repaintImage(); return; }
    animate(m_scanAnimation, timing.scan, QEasingCurve::InOutSine, [this](qreal t) {
        m_scan = t; repaintImage();
    }, [this] { finishScan(); });
}

void LiveTextLayer::reveal() {
    m_pendingReveal = false;
    const bool copyAllNow = copyOnly() || m_copyAllPending;
    m_copyAllPending = false;
    if (copyAllNow) {
        m_phase = Phase::CopyFlash;
        const QString text = QString::fromStdString(joinOcrText(m_results.results));
        if (!copyTextToClipboardDetached(text)) { fail(uiText("Could not copy text to the clipboard")); return; }
        const int count = text.toUcs4().size();
        QString message = fallback() && !m_fallbackWarned ? uiText("Engine has no text positions — copied all text") : uiText("Copied %1 characters").arg(count);
        if (fallback()) m_fallbackWarned = true;
        const int total = timing.flashIn + timing.flashHold + timing.flashOut;
        animate(m_phaseAnimation, total, QEasingCurve::Linear, [this, total](qreal t) {
            const qreal elapsed = t * total;
            m_reveal = elapsed < timing.flashIn ? outCubic(elapsed / timing.flashIn) :
                       elapsed < timing.flashIn + timing.flashHold ? 1 : 1 - outCubic((elapsed - timing.flashIn - timing.flashHold) / timing.flashOut);
            m_opacity = m_reveal; repaintImage();
        }, [this, message] { turnOff(true); toast(message); });
        return;
    }
    m_phase = Phase::Reveal;
    const int lastRow = m_layout.runs.empty() ? 0 : m_layout.runs.back().row;
    const int stagger = std::min(timing.staggerCap, lastRow * timing.stagger);
    animate(m_phaseAnimation, stagger + timing.glow, QEasingCurve::Linear,
        [this](qreal t) { m_reveal = t; repaintImage(); }, [this] { m_phase = Phase::Idle; m_reveal = 1; repaintImage(); });
}

void LiveTextLayer::translateSelection() {
    if (!m_on || !translateAvailable()) return;
    const QString text = selectedText().trimmed();
    if (text.isEmpty()) return;
    const QPainterPath selPath = m_transform.map(activeLayout().selection(m_anchor, m_caret));
    m_translateAnchorRect = !selPath.isEmpty() ? selPath.boundingRect() : QRectF(imageRect().center(), QSizeF(2, 2));
    m_retryImageAfterInstall = false;
    m_translateCard->show();
    m_translateCard->raise();
    startSelectionTranslation(text);
}

void LiveTextLayer::startSelectionTranslation(const QString& text) {
    ++m_translateGen;
    m_translateCancel.store(true);
    if (m_translateWorker.joinable()) m_translateWorker.join();
    m_translateCancel.store(false);

    m_translateInputText = text;
    m_translateOutputText.clear();
    m_translateError.clear();
    m_translateModelMissing = false;
    m_translateBusy = true;
    updateTranslateCardUi();

    const quint64 gen = m_translateGen;
    const TranslateConfig config = m_translateConfig;
    TranslateRequest req;
    req.texts = {text.toStdString()};
    req.sourceLanguage = m_translateSourceLang;
    req.targetLanguage = m_translateTargetLang;
    req.uiLocale = activeUiLanguage().toStdString();

    m_translateWorker = std::jthread([this, gen, config, req = std::move(req)]() mutable {
        TranslateResponse resp = runTranslation(config, req, &m_translateCancel);
        if (m_translateCancel.load()) return;
        QMetaObject::invokeMethod(this, [this, gen, resp = std::move(resp)]() mutable {
            receiveSelectionTranslation(gen, std::move(resp));
        }, Qt::QueuedConnection);
    });
}

void LiveTextLayer::receiveSelectionTranslation(quint64 generation, TranslateResponse response) {
    if (generation != m_translateGen || !m_on) return;
    m_translateBusy = false;
    if (!response.detectedSourceLanguage.empty())
        m_lastDetectedSource = response.detectedSourceLanguage;
    if (!response.resolvedTargetLanguage.empty())
        m_lastResolvedTarget = response.resolvedTargetLanguage;
    if (!response.engineUsed.empty())
        m_lastEngineUsed = response.engineUsed;

    if (response.modelMissing) {
        m_translateModelMissing = true;
        m_translateError.clear();
        m_translateOutputText.clear();
        updateTranslateCardUi();
        return;
    }
    if (!response.ok || response.translations.empty()) {
        m_translateError = response.error.empty() ? uiText("Translation failed") : QString::fromStdString(response.error);
        updateTranslateCardUi();
        return;
    }
    m_translateModelMissing = false;
    m_translateError.clear();
    m_translateOutputText = QString::fromStdString(response.translations.front());
    updateTranslateCardUi();
    updateModeBar();
    emit translationReady();
}

void LiveTextLayer::translateImage() {
    if (!m_on || !translateAvailable() || m_layout.blocks.empty()) return;

    const std::string engineReq = m_translateConfig.engine.empty() ? std::string("auto") : m_translateConfig.engine;

    // Instant cache lookup for (image, source, target, engine preference).
    for (const auto& entry : m_imageTranslateCache) {
        if (entry.imageKey == m_sourceCacheKey &&
            entry.sourceLang == m_translateSourceLang &&
            entry.targetLang == m_translateTargetLang &&
            entry.enginePref == engineReq &&
            entry.blockTranslations.size() == m_layout.blocks.size()) {
            m_lastDetectedSource = entry.detectedSource;
            m_lastResolvedTarget = entry.resolvedTarget;
            m_lastEngineUsed = entry.engineUsed;
            buildTranslatedPlates(entry.blockTranslations);
            m_translatedView = true;
            m_anchor = m_caret = m_hoveredRun = -1;
            updateModeBar();
            if (m_translateCard && m_translateCard->isVisible())
                updateTranslateCardUi();
            updateSelectionBar();
            repaintImage();
            emit stateChanged();
            emit translationReady();
            return;
        }
    }

    ++m_imageTranslateGen;
    m_imageTranslateCancel.store(true);
    if (m_imageTranslateWorker.joinable()) m_imageTranslateWorker.join();
    m_imageTranslateCancel.store(false);

    m_imageTranslateBusy = true;
    updateModeBar();
    repaintImage();

    const quint64 gen = m_imageTranslateGen;
    const TranslateConfig config = m_translateConfig;
    const std::string srcReq = m_translateSourceLang;
    const std::string tgtReq = m_translateTargetLang;
    TranslateRequest req;
    req.texts.reserve(m_layout.blocks.size());
    for (const auto& blk : m_layout.blocks)
        req.texts.push_back(blk.text.toStdString());
    req.sourceLanguage = srcReq;
    req.targetLanguage = tgtReq;
    req.uiLocale = activeUiLanguage().toStdString();

    m_imageTranslateWorker = std::jthread([this, gen, config, srcReq, tgtReq, engineReq, req = std::move(req)]() mutable {
        TranslateResponse resp = runTranslation(config, req, &m_imageTranslateCancel);
        if (m_imageTranslateCancel.load()) return;
        QMetaObject::invokeMethod(this, [this, gen, srcReq, tgtReq, engineReq, resp = std::move(resp)]() mutable {
            receiveImageTranslation(gen, srcReq, tgtReq, engineReq, std::move(resp));
        }, Qt::QueuedConnection);
    });
}

void LiveTextLayer::receiveImageTranslation(quint64 generation, std::string sourceReq, std::string targetReq, std::string engineReq, TranslateResponse response) {
    if (generation != m_imageTranslateGen || !m_on) return;
    m_imageTranslateBusy = false;
    update();

    if (!response.detectedSourceLanguage.empty())
        m_lastDetectedSource = response.detectedSourceLanguage;
    if (!response.resolvedTargetLanguage.empty())
        m_lastResolvedTarget = response.resolvedTargetLanguage;
    if (!response.engineUsed.empty())
        m_lastEngineUsed = response.engineUsed;

    if (response.modelMissing) {
        m_translatedView = false;
        m_retryImageAfterInstall = true;
        m_translateModelMissing = true;
        m_translateError.clear();
        m_translateOutputText.clear();
        m_translateAnchorRect = QRectF(imageRect().center(), QSizeF(2, 2));
        m_translateCard->show();
        m_translateCard->raise();
        updateModeBar();
        updateTranslateCardUi();
        return;
    }
    if (!response.ok || response.translations.size() != m_layout.blocks.size()) {
        m_translatedView = false;
        updateModeBar();
        const QString err = response.error.empty() ? uiText("Translation failed") : QString::fromStdString(response.error);
        shake();
        toast(err);
        emit feedback(err, true);
        return;
    }

    std::vector<QString> blockTexts;
    blockTexts.reserve(response.translations.size());
    for (const auto& s : response.translations)
        blockTexts.push_back(QString::fromStdString(s));

    // Cache up to 8 language/engine variants for instant toggling.
    if (m_imageTranslateCache.size() >= 8)
        m_imageTranslateCache.erase(m_imageTranslateCache.begin());
    m_imageTranslateCache.push_back(ImageTranslateCacheEntry{
        .imageKey = m_sourceCacheKey,
        .sourceLang = std::move(sourceReq),
        .targetLang = std::move(targetReq),
        .enginePref = std::move(engineReq),
        .detectedSource = m_lastDetectedSource,
        .resolvedTarget = m_lastResolvedTarget,
        .engineUsed = m_lastEngineUsed,
        .blockTranslations = blockTexts,
    });

    buildTranslatedPlates(blockTexts);
    m_translatedView = true;
    m_anchor = m_caret = m_hoveredRun = -1;
    updateModeBar();
    if (m_translateCard && m_translateCard->isVisible())
        updateTranslateCardUi();
    updateSelectionBar();
    repaintImage();
    emit stateChanged();
    emit translationReady();
}

void LiveTextLayer::buildTranslatedPlates(const std::vector<QString>& blockTranslations) {
    m_translatedPlates.clear();
    m_translatedLayout = {};
    if (m_base.isNull() || blockTranslations.size() != m_layout.blocks.size())
        return;

    const std::size_t nBlocks = m_layout.blocks.size();
    const QRectF imgBounds(m_base.rect());
    std::vector<OcrResult> syntheticLines;
    m_translatedPlates.reserve(nBlocks);

    auto hasAnyLetter = [](const QString& text) {
        for (QChar ch : text) {
            if (ch.isLetter())
                return true;
        }
        return false;
    };

    // Pass 1: Sample colors, ink bounds & initial pixel sizes across all letter-bearing blocks.
    std::vector<PlateColors> blockColors(nBlocks);
    std::vector<int> blockMatchedPx(nBlocks, 16);
    std::vector<std::size_t> validIndices;
    validIndices.reserve(nBlocks);

    for (std::size_t i = 0; i < nBlocks; ++i) {
        const auto& blk = m_layout.blocks[i];
        const QString translated = blockTranslations[i].trimmed();
        // Skip pure-punctuation / symbol-only blocks (no letters) that pass through untranslated,
        // so stray photo-contour noise never masks underlying photo details with a stray patch.
        if (translated.isEmpty() || !hasAnyLetter(blk.text))
            continue;
        const QRectF coverSource = blk.tightUnionRect.isValid() && !blk.tightUnionRect.isEmpty()
            ? blk.tightUnionRect
            : blk.rect;
        blockColors[i] = samplePlateColors(m_base, coverSource, blk.lines);
        blockMatchedPx[i] = estimateOriginalPixelSize(
            blk, font(),
            blockColors[i].measuredInkHeights.empty() ? nullptr : &blockColors[i].measuredInkHeights,
            blockColors[i].busyBackground);
        validIndices.push_back(i);
    }
    if (validIndices.empty())
        return;

    // Preliminary font weight per block before tier clustering so clearly Normal subtitles
    // never accidentally merge into Bold heading tiers of similar size.
    std::vector<int> initialPx;
    initialPx.reserve(validIndices.size());
    for (std::size_t idx : validIndices)
        initialPx.push_back(blockMatchedPx[idx]);
    std::sort(initialPx.begin(), initialPx.end());
    const int initialMedianPx = initialPx[initialPx.size() / 2];

    std::vector<QFont::Weight> blockWeights(nBlocks, QFont::Normal);
    for (std::size_t idx : validIndices) {
        const auto& blk = m_layout.blocks[idx];
        const PlateColors& colors = blockColors[idx];
        const int matchedPx = blockMatchedPx[idx];
        if (colors.busyBackground) {
            if (blk.lineCount == 1 && (matchedPx >= 22 || matchedPx >= qRound(initialMedianPx * 1.12)))
                blockWeights[idx] = QFont::Bold;
            else if (matchedPx >= 18)
                blockWeights[idx] = QFont::DemiBold;
            else
                blockWeights[idx] = QFont::Normal;
        } else if (colors.bold || (blk.lineCount == 1 && matchedPx >= qRound(initialMedianPx * 1.22) && colors.fgCoverage >= 0.25)) {
            blockWeights[idx] = QFont::Bold;
        } else if (colors.fgCoverage >= 0.305 || (blk.lineCount == 1 && matchedPx >= qRound(initialMedianPx * 1.22) && colors.fgCoverage >= 0.21)) {
            blockWeights[idx] = QFont::DemiBold;
        } else {
            blockWeights[idx] = QFont::Normal;
        }
    }

    // Pass 2: Cross-block typographic tier normalization — cluster nearby font sizes
    // (within ±14% or ±2.5 px) and snap each cluster to its median pixel size so sibling
    // headings and sibling paragraphs render with crisp typographic consistency.
    std::vector<std::size_t> bySize = validIndices;
    std::sort(bySize.begin(), bySize.end(), [&](std::size_t a, std::size_t b) {
        return blockMatchedPx[a] < blockMatchedPx[b];
    });
    std::vector<std::vector<std::size_t>> tiers;
    for (std::size_t idx : bySize) {
        const int px = blockMatchedPx[idx];
        if (tiers.empty()) {
            tiers.push_back({idx});
            continue;
        }
        const int prevPx = blockMatchedPx[tiers.back().back()];
        const int minPx = blockMatchedPx[tiers.back().front()];
        const double stepTol = std::max(2.5, static_cast<double>(prevPx) * 0.14);
        const double spanTol = std::max(3.5, static_cast<double>(minPx) * 0.18);
        if (static_cast<double>(px - prevPx) <= stepTol &&
            static_cast<double>(px - minPx) <= spanTol) {
            tiers.back().push_back(idx);
        } else {
            tiers.push_back({idx});
        }
    }
    for (const auto& tier : tiers) {
        const int tierMedian = blockMatchedPx[tier[tier.size() / 2]];
        for (std::size_t idx : tier)
            blockMatchedPx[idx] = tierMedian;
    }

    // Harmonize borderline font weights across same-tier sibling blocks without overriding
    // clearly distinct flat-UI weights (e.g., a crisp Normal subtitle near a Bold heading size).
    for (const auto& tier : tiers) {
        if (tier.size() < 2) continue;
        std::size_t boldCount = 0;
        std::size_t normalCount = 0;
        for (std::size_t idx : tier) {
            if (blockWeights[idx] >= QFont::Bold) ++boldCount;
            else if (blockWeights[idx] <= QFont::Normal) ++normalCount;
        }
        const bool majorityBold = (boldCount * 2 > tier.size());
        const bool majorityNormal = (normalCount * 2 > tier.size());
        for (std::size_t idx : tier) {
            const PlateColors& colors = blockColors[idx];
            if (majorityBold && blockWeights[idx] != QFont::Bold) {
                if (colors.busyBackground || colors.fgCoverage >= 0.26)
                    blockWeights[idx] = QFont::Bold;
            } else if (majorityNormal && blockWeights[idx] != QFont::Normal) {
                if (colors.busyBackground || colors.fgCoverage < 0.36)
                    blockWeights[idx] = QFont::Normal;
            }
        }
    }

    // Pass 3: Detect tilted single-run banners, centered single-line blocks, and shared left column margins.
    struct TiltInfo {
        bool active = false;
        double angleDeg = 0.0;
        QPointF pivot;
        QRectF localOrigBounds;
    };
    std::vector<TiltInfo> tiltInfos(nBlocks);
    std::vector<bool> blockCentered(nBlocks, false);
    std::vector<double> trueLeft(nBlocks, 0.0);
    std::vector<double> snappedLeft(nBlocks, 0.0);
    std::vector<std::size_t> leftAlignedIndices;
    leftAlignedIndices.reserve(validIndices.size());

    for (std::size_t i : validIndices) {
        const auto& blk = m_layout.blocks[i];
        trueLeft[i] = (blockColors[i].measuredInkLeft >= 0.0)
            ? blockColors[i].measuredInkLeft
            : blk.rect.left();
        snappedLeft[i] = trueLeft[i];
        if (blk.lineCount == 1 && blk.runIndices.size() == 1) {
            const int rIdx = blk.runIndices.front();
            if (rIdx >= 0 && static_cast<std::size_t>(rIdx) < m_layout.runs.size()) {
                const auto& run = m_layout.runs[static_cast<std::size_t>(rIdx)];
                const QPointF p00 = run.fromUnit.map(QPointF(0.0, 0.0));
                const QPointF p10 = run.fromUnit.map(QPointF(1.0, 0.0));
                const QPointF p01 = run.fromUnit.map(QPointF(0.0, 1.0));
                const QPointF p11 = run.fromUnit.map(QPointF(1.0, 1.0));
                constexpr double kRadToDeg = 180.0 / 3.14159265358979323846;
                const double angle = std::atan2(p10.y() - p00.y(), p10.x() - p00.x()) * kRadToDeg;
                const double runLen = std::hypot(p10.x() - p00.x(), p10.y() - p00.y());
                const double runH = std::hypot(p01.x() - p00.x(), p01.y() - p00.y());
                if (std::abs(angle) >= 2.0 && std::abs(angle) <= 45.0 && runLen >= 20.0 && runH >= 10.0) {
                    const QPointF pivot = (p00 + p10 + p01 + p11) * 0.25;
                    QTransform invRot;
                    invRot.translate(pivot.x(), pivot.y());
                    invRot.rotate(-angle);
                    invRot.translate(-pivot.x(), -pivot.y());
                    const QRectF localOrig = invRot.map(run.area.toFillPolygon()).boundingRect();
                    if (localOrig.width() >= 16.0 && localOrig.height() >= 8.0) {
                        tiltInfos[i] = {true, angle, pivot, localOrig};
                    }
                }
            }
        }
        if (tiltInfos[i].active) {
            blockCentered[i] = true;
            continue;
        }
        const bool centered =
            blk.lineCount == 1 &&
            std::abs(blk.rect.center().x() - imgBounds.center().x()) <= std::max(16.0, imgBounds.width() * 0.05) &&
            blk.rect.left() > imgBounds.left() + imgBounds.width() * 0.10 &&
            blk.rect.right() < imgBounds.right() - imgBounds.width() * 0.10;
        blockCentered[i] = centered;
        if (!centered)
            leftAlignedIndices.push_back(i);
    }

    // Group left-aligned blocks whose true left margins are within <= 10px into shared column axes.
    std::sort(leftAlignedIndices.begin(), leftAlignedIndices.end(), [&](std::size_t a, std::size_t b) {
        return trueLeft[a] < trueLeft[b];
    });
    std::vector<std::vector<std::size_t>> columns;
    for (std::size_t idx : leftAlignedIndices) {
        const double x = trueLeft[idx];
        if (columns.empty()) {
            columns.push_back({idx});
            continue;
        }
        const double prevX = trueLeft[columns.back().back()];
        const double minX = trueLeft[columns.back().front()];
        if ((x - prevX) <= 10.0 && (x - minX) <= 12.0) {
            columns.back().push_back(idx);
        } else {
            columns.push_back({idx});
        }
    }
    for (const auto& col : columns) {
        if (col.size() < 2) continue;
        const double colLeft = trueLeft[col[col.size() / 2]];
        for (std::size_t idx : col) {
            const auto& blk = m_layout.blocks[idx];
            const PlateColors& colors = blockColors[idx];
            double targetLeft = colLeft;
            if (!colors.busyBackground && colLeft < trueLeft[idx]) {
                // Verify uniform card background directly down to colLeft - 2 without pushback,
                // so blocks inside the same card/column genuinely snap to colLeft (0px drift).
                const QRectF cover = blk.tightUnionRect.isValid() && !blk.tightUnionRect.isEmpty()
                    ? blk.tightUnionRect
                    : blk.rect;
                const QRect b = m_base.rect();
                const int topY = std::clamp(qFloor(cover.top()), b.top(), b.bottom());
                const int botY = std::clamp(qCeil(cover.bottom()), topY, b.bottom());
                const int startX = std::clamp(qFloor(trueLeft[idx]) - 2, b.left(), b.right());
                const int minX = std::clamp(qFloor(colLeft) - 2, b.left(), startX);
                int lastUniformX = startX;
                for (int x = startX; x >= minX; --x) {
                    bool uniform = true;
                    for (int k = 0; k <= 4; ++k) {
                        const int y = topY + ((botY - topY) * k) / 4;
                        if (manhattanColorDist(m_base.pixel(x, y), colors.rawBg) > 45) {
                            uniform = false;
                            break;
                        }
                    }
                    if (!uniform) break;
                    lastUniformX = x;
                }
                if (lastUniformX > minX)
                    targetLeft = std::max(colLeft, static_cast<double>(lastUniformX) + 3.0);
            }
            snappedLeft[idx] = targetLeft;
        }
    }

    // Pass 4: Lay out each plate with consistent alignment, midline, proportional padding & blurred backdrop.
    for (std::size_t i : validIndices) {
        const auto& blk = m_layout.blocks[i];
        const QString translated = blockTranslations[i].trimmed();
        const QRectF coverSource = blk.tightUnionRect.isValid() && !blk.tightUnionRect.isEmpty()
            ? blk.tightUnionRect
            : blk.rect;
        const double avgH = std::max(10.0, blk.avgLineHeight);
        const PlateColors& colors = blockColors[i];
        const int matchedPx = blockMatchedPx[i];

        QFont blockFont = font();
        blockFont.setWeight(blockWeights[i]);

        auto normalizedLineStep = [&](int px) -> double {
            QFont probe = blockFont;
            probe.setPixelSize(std::max(9, px));
            const QFontMetricsF probeFm(probe);
            const double minStep = probeFm.height() * 1.15;
            const double maxStep = probeFm.height() * 1.50;
            if (blk.lineCount >= 2 && blk.lineStep > 0.0) {
                const double scaled = blk.lineStep * (static_cast<double>(px) / static_cast<double>(std::max(1, matchedPx)));
                return std::clamp(scaled, minStep, maxStep);
            }
            return std::clamp(probeFm.height() * 1.24, minStep, maxStep);
        };

        const int blurRadius = std::clamp(qRound(avgH * 0.30), 6, 16);

        if (tiltInfos[i].active) {
            const double tiltAngleDeg = tiltInfos[i].angleDeg;
            const QPointF tiltPivot = tiltInfos[i].pivot;
            const QRectF localOrigBounds = tiltInfos[i].localOrigBounds;

            const double availableW = std::clamp(
                std::max(localOrigBounds.width(), localOrigBounds.width() * 1.35),
                24.0, std::max(24.0, imgBounds.width() * 0.90));
            const double initPadY = std::clamp(matchedPx * 0.22, 4.0, 7.0);
            const double availableH = std::max(localOrigBounds.height() * 2.2, localOrigBounds.height() + initPadY * 4.0);

            FittedLines fitted;
            bool fitFound = false;
            const int minSinglePx = std::max(10, qRound(matchedPx * 0.80));
            for (int px = matchedPx; px >= minSinglePx; --px) {
                fitted = layoutWrappedText(translated, blockFont, px, availableW, normalizedLineStep(px));
                if (fitted.texts.size() <= 1 && fitted.maxLineWidth <= availableW + 1.0) {
                    fitFound = true;
                    break;
                }
            }
            if (!fitFound) {
                for (int px = matchedPx; px >= 9; --px) {
                    fitted = layoutWrappedText(translated, blockFont, px, availableW, normalizedLineStep(px));
                    if (fitted.totalHeight <= availableH + 2.0 || px == 9)
                        break;
                }
            }

            const int fittedPx = std::max(9, fitted.font.pixelSize());
            const double padX = std::clamp(fittedPx * 0.30, 6.0, 11.0);
            const double padY = std::clamp(fittedPx * 0.22, 4.0, 7.0);
            const QRectF localMask = localOrigBounds.adjusted(-padX, -padY, padX, padY);
            const QFontMetricsF fm(fitted.font);
            const double opticalOffset = fm.ascent() - fm.capHeight() * 0.5 + fm.descent() * 0.12;
            double yStart = (fitted.texts.size() <= 1)
                ? (localOrigBounds.center().y() - opticalOffset)
                : (localMask.top() + std::max(padY, (localMask.height() - fitted.totalHeight) * 0.5));
            yStart = std::clamp(yStart, localMask.top() + padY * 0.5,
                                std::max(localMask.top() + padY * 0.5, localMask.bottom() - fitted.totalHeight - padY * 0.5));

            const bool centerRotated = (fitted.texts.size() <= 1);
            TranslatedPlate plate;
            plate.bgColor = colors.bg;
            plate.borderColor = colors.border;
            plate.fgColor = colors.fg;
            plate.textShadowColor = colors.textShadow;
            plate.translatedText = translated;
            plate.font = fitted.font;
            plate.alignment = centerRotated ? Qt::AlignHCenter : Qt::AlignLeft;
            plate.frostedPill = colors.busyBackground;
            plate.darkBackdrop = colors.darkBackdrop;
            plate.angleDeg = tiltAngleDeg;
            plate.pivot = tiltPivot;
            plate.wrappedLines = fitted.texts;
            plate.lineRects.reserve(fitted.rects.size());

            QRectF renderedUnion;
            for (std::size_t k = 0; k < fitted.rects.size(); ++k) {
                const double lw = std::min(availableW, fitted.rects[k].width() + 2.0);
                const double lx = centerRotated
                    ? (localOrigBounds.center().x() - lw * 0.5)
                    : localOrigBounds.left();
                const QRectF lr(lx, yStart + fitted.rects[k].top(), lw, fitted.rects[k].height() + 1.0);
                plate.lineRects.push_back(lr);
                renderedUnion = renderedUnion.isEmpty() ? lr : renderedUnion.united(lr);
            }

            QRectF plateRect = localMask;
            if (!renderedUnion.isEmpty())
                plateRect = plateRect.united(renderedUnion.adjusted(-padX, -padY, padX, padY));
            plate.rect = plateRect;
            plate.blurredBackdrop = makeBlurredBackdrop(
                m_base, plate.rect, plate.angleDeg, plate.pivot, blurRadius, !colors.busyBackground, colors.rawBg);

            QTransform fwdRot;
            fwdRot.translate(tiltPivot.x(), tiltPivot.y());
            fwdRot.rotate(tiltAngleDeg);
            fwdRot.translate(-tiltPivot.x(), -tiltPivot.y());

            for (std::size_t k = 0; k < plate.lineRects.size(); ++k) {
                plate.lineRects[k] = plate.lineRects[k].intersected(plateRect);
                const QRectF& lr = plate.lineRects[k];
                if (k < plate.wrappedLines.size() && !plate.wrappedLines[k].isEmpty() && lr.width() >= 2.0 && lr.height() >= 2.0) {
                    const QPointF c0 = fwdRot.map(QPointF(lr.left(), lr.top()));
                    const QPointF c1 = fwdRot.map(QPointF(lr.right(), lr.top()));
                    const QPointF c2 = fwdRot.map(QPointF(lr.right(), lr.bottom()));
                    const QPointF c3 = fwdRot.map(QPointF(lr.left(), lr.bottom()));
                    OcrResult res;
                    res.text = plate.wrappedLines[k].toUtf8().toStdString();
                    res.poly = {{c0.x(), c0.y()}, {c1.x(), c1.y()}, {c2.x(), c2.y()}, {c3.x(), c3.y()}};
                    res.level = OcrLevel::Line;
                    syntheticLines.push_back(std::move(res));
                }
            }
            m_translatedPlates.push_back(std::move(plate));
            continue;
        }

        const bool centered = blockCentered[i];
        const double anchorLeft = centered ? blk.rect.left() : snappedLeft[i];

        // Compute non-colliding neighbor limits and uniform card background interior edges.
        double neighborRight = imgBounds.right() - 6.0;
        double neighborLeft = imgBounds.left() + 6.0;
        double neighborBottom = imgBounds.bottom() - 6.0;
        double neighborTop = imgBounds.top() + 6.0;
        for (std::size_t j : validIndices) {
            if (j == i) continue;
            const QRectF other = m_layout.blocks[j].tightUnionRect.isValid() && !m_layout.blocks[j].tightUnionRect.isEmpty()
                ? m_layout.blocks[j].tightUnionRect
                : m_layout.blocks[j].rect;
            const double vOverlap = std::min(blk.rect.bottom() + 6.0, other.bottom()) -
                                    std::max(blk.rect.top() - 6.0, other.top());
            if (vOverlap > 0.0) {
                if (other.left() >= blk.rect.right() - 2.0)
                    neighborRight = std::min(neighborRight, other.left() - 14.0);
                if (other.right() <= blk.rect.left() + 2.0)
                    neighborLeft = std::max(neighborLeft, other.right() + 14.0);
            }
            const double hOverlap = std::min(blk.rect.right() + 12.0, other.right()) -
                                    std::max(blk.rect.left() - 12.0, other.left());
            if (hOverlap > 0.0) {
                if (other.top() >= blk.rect.bottom() - 2.0)
                    neighborBottom = std::min(neighborBottom, other.top() - 8.0);
                if (other.bottom() <= blk.rect.top() + 2.0)
                    neighborTop = std::max(neighborTop, other.bottom() + 8.0);
            }
        }

        const double safeRight = colors.busyBackground
            ? neighborRight
            : std::min(neighborRight, measureSafeBgRight(m_base, coverSource, colors.rawBg, neighborRight));
        const double safeLeft = centered
            ? (colors.busyBackground ? neighborLeft : std::max(neighborLeft, measureSafeBgLeft(m_base, coverSource, colors.rawBg, neighborLeft)))
            : anchorLeft;
        const double safeBottom = colors.busyBackground
            ? neighborBottom
            : std::min(neighborBottom, measureSafeBgBottom(m_base, coverSource, colors.rawBg, neighborBottom));

        const double maxExtraW = colors.busyBackground
            ? std::max(blk.rect.width() * 0.40, 110.0)
            : ((blk.lineCount == 1)
                ? std::max(blk.rect.width() * 0.85, 220.0)
                : std::max(blk.rect.width() * 0.55, 160.0));
        double availableW = blk.rect.width();
        if (centered) {
            const double halfSpan = std::min(blk.rect.center().x() - safeLeft, safeRight - blk.rect.center().x());
            availableW = std::max(blk.rect.width(), std::min(halfSpan * 2.0, blk.rect.width() + maxExtraW));
        } else {
            availableW = std::max(blk.rect.width(), std::min(safeRight - anchorLeft, blk.rect.width() + maxExtraW));
        }
        availableW = std::clamp(availableW, 24.0, std::max(24.0, imgBounds.width() - 12.0));
        const double initPadY = std::clamp(matchedPx * 0.22, 4.0, 7.0);
        const double availableH = std::max(coverSource.height() + initPadY * 2.0, safeBottom - coverSource.top());

        // Fit translated text starting at tier-normalized matchedPx with gentle shrink clamping.
        FittedLines fitted;
        const bool isSingleLineBlock = (blk.lineCount <= 1 && !translated.contains(QLatin1Char('\n')));
        bool fitFound = false;
        if (isSingleLineBlock) {
            const int minSinglePx = std::max(10, qRound(matchedPx * 0.80));
            for (int px = matchedPx; px >= minSinglePx; --px) {
                fitted = layoutWrappedText(translated, blockFont, px, availableW, normalizedLineStep(px));
                if (fitted.texts.size() <= 1 && fitted.maxLineWidth <= availableW + 1.0) {
                    fitFound = true;
                    break;
                }
            }
        }
        if (!fitFound) {
            const int softMinPx = std::max(10, qRound(matchedPx * 0.82));
            bool softFit = false;
            for (int px = matchedPx; px >= softMinPx; --px) {
                fitted = layoutWrappedText(translated, blockFont, px, availableW, normalizedLineStep(px));
                if (fitted.totalHeight <= availableH + 2.0) {
                    softFit = true;
                    break;
                }
            }
            if (!softFit) {
                for (int px = softMinPx - 1; px >= 9; --px) {
                    fitted = layoutWrappedText(translated, blockFont, px, availableW, normalizedLineStep(px));
                    if (fitted.totalHeight <= availableH + 2.0 || px == 9)
                        break;
                }
            }
        }

        const int fittedPx = std::max(9, fitted.font.pixelSize());
        const double padX = std::clamp(fittedPx * 0.30, 6.0, 11.0);
        double padY = std::clamp(fittedPx * 0.22, 4.0, 7.0);
        // Prevent vertical plate overlap when two blocks sit tightly stacked on dense pages.
        const double tightSpaceBelow = std::max(0.0, neighborBottom - coverSource.bottom());
        const double tightSpaceAbove = std::max(0.0, coverSource.top() - neighborTop);
        if (tightSpaceBelow < padY || tightSpaceAbove < padY)
            padY = std::clamp(std::min(tightSpaceBelow, tightSpaceAbove), 3.0, padY);

        const QRectF maskRect = coverSource.adjusted(-padX, -padY, padX, padY).intersected(imgBounds);
        if (maskRect.width() < 10.0 || maskRect.height() < 8.0)
            continue;

        const QFontMetricsF fm(fitted.font);
        double yStart = 0.0;
        if (blk.lineCount <= 1 && fitted.texts.size() <= 1) {
            // Optical vertical midline alignment so single-line translated text sits on the exact
            // vertical center of the original ink (zero vertical jump on both flat UI and photos).
            const double origCenterY =
                (colors.measuredFirstInkTop >= 0.0 && colors.measuredFirstInkBottom >= colors.measuredFirstInkTop)
                ? (colors.measuredFirstInkTop + colors.measuredFirstInkBottom) * 0.5
                : coverSource.center().y();
            const double opticalCenterOffset = fm.ascent() - fm.capHeight() * 0.5 + fm.descent() * 0.12;
            yStart = origCenterY - opticalCenterOffset;
            if (colors.busyBackground || coverSource.height() > fitted.totalHeight * 1.35) {
                const double minY = maskRect.top() + padY * 0.5;
                const double maxY = std::max(minY, maskRect.bottom() - fitted.totalHeight - padY * 0.5);
                yStart = std::clamp(yStart, minY, maxY);
            }
        } else {
            const double capLead = std::max(0.0, fm.ascent() - fm.capHeight());
            const double anchorTop = (colors.measuredFirstInkTop >= 0.0) ? colors.measuredFirstInkTop : coverSource.top();
            yStart = anchorTop - capLead * 0.75;
            if (colors.busyBackground) {
                yStart = maskRect.top() + std::max(padY, (maskRect.height() - fitted.totalHeight) * 0.5);
            }
        }
        yStart = std::clamp(yStart, imgBounds.top() + padY,
                            std::max(imgBounds.top() + padY, imgBounds.bottom() - fitted.totalHeight - padY));

        TranslatedPlate plate;
        plate.bgColor = colors.bg;
        plate.borderColor = colors.border;
        plate.fgColor = colors.fg;
        plate.textShadowColor = colors.textShadow;
        plate.translatedText = translated;
        plate.font = fitted.font;
        plate.alignment = centered ? Qt::AlignHCenter : Qt::AlignLeft;
        plate.frostedPill = colors.busyBackground;
        plate.darkBackdrop = colors.darkBackdrop;
        plate.wrappedLines = fitted.texts;
        plate.lineRects.reserve(fitted.rects.size());

        QRectF renderedUnion;
        for (std::size_t k = 0; k < fitted.rects.size(); ++k) {
            const double lw = std::min(availableW, fitted.rects[k].width() + 2.0);
            double lx = centered ? (blk.rect.center().x() - lw * 0.5) : anchorLeft;
            lx = std::clamp(lx, imgBounds.left() + padX,
                            std::max(imgBounds.left() + padX, imgBounds.right() - lw - padX));
            const QRectF lr(lx, yStart + fitted.rects[k].top(), lw, fitted.rects[k].height() + 1.0);
            plate.lineRects.push_back(lr);
            renderedUnion = renderedUnion.isEmpty() ? lr : renderedUnion.united(lr);
        }

        QRectF plateRect = maskRect;
        if (!renderedUnion.isEmpty())
            plateRect = plateRect.united(renderedUnion.adjusted(-padX, -padY, padX, padY));
        plateRect = plateRect.intersected(imgBounds);
        plate.rect = plateRect;
        plate.blurredBackdrop = makeBlurredBackdrop(
            m_base, plate.rect, 0.0, {}, blurRadius, !colors.busyBackground, colors.rawBg);

        for (std::size_t k = 0; k < plate.lineRects.size(); ++k) {
            plate.lineRects[k] = plate.lineRects[k].intersected(plateRect);
            const QRectF& lr = plate.lineRects[k];
            if (k < plate.wrappedLines.size() && !plate.wrappedLines[k].isEmpty() && lr.width() >= 2.0 && lr.height() >= 2.0) {
                OcrResult res;
                res.text = plate.wrappedLines[k].toUtf8().toStdString();
                res.poly = {{lr.left(), lr.top()}, {lr.right(), lr.top()}, {lr.right(), lr.bottom()}, {lr.left(), lr.bottom()}};
                res.level = OcrLevel::Line;
                syntheticLines.push_back(std::move(res));
            }
        }
        m_translatedPlates.push_back(std::move(plate));
    }

    if (!syntheticLines.empty())
        m_translatedLayout.setResults(syntheticLines);
}

void LiveTextLayer::paintTranslatedPlates(QPainter& painter, const QTransform& transform, qreal opacity) const {
    if (m_translatedPlates.empty()) return;
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setRenderHint(QPainter::TextAntialiasing, true);
    painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
    painter.setOpacity(opacity);
    painter.setTransform(transform, true);

    for (const auto& plate : m_translatedPlates) {
        painter.save();
        if (std::abs(plate.angleDeg) >= 0.5) {
            painter.translate(plate.pivot);
            painter.rotate(plate.angleDeg);
            painter.translate(-plate.pivot);
        }

        const qreal radius = std::clamp(std::min(plate.rect.width(), plate.rect.height()) * 0.20, 6.0, 11.0);
        QPainterPath pillPath;
        pillPath.addRoundedRect(plate.rect, radius, radius);

        // Gentle outer drop shadow on busy-photo glass pills so they lift cleanly off highlights.
        if (plate.frostedPill) {
            painter.setPen(Qt::NoPen);
            painter.setBrush(plate.darkBackdrop ? QColor(0, 0, 0, 44) : QColor(15, 23, 42, 26));
            painter.drawRoundedRect(plate.rect.adjusted(-0.5, 0.75, 0.5, 1.75), radius + 0.75, radius + 0.75);
        }

        // True frosted-glass translucent backdrop: blurred underlying photo/surface + translucent glass tint.
        painter.save();
        painter.setClipPath(pillPath, Qt::IntersectClip);
        if (!plate.blurredBackdrop.isNull()) {
            painter.drawImage(plate.rect, plate.blurredBackdrop);
        }
        painter.fillRect(plate.rect, plate.bgColor);
        painter.restore();

        // Delicate 1px translucent glass border rim.
        if (plate.borderColor.alpha() > 0) {
            painter.setPen(QPen(plate.borderColor, 1.0));
            painter.setBrush(Qt::NoBrush);
            painter.drawRoundedRect(
                plate.rect.adjusted(0.5, 0.5, -0.5, -0.5),
                std::max<qreal>(1.0, radius - 0.5),
                std::max<qreal>(1.0, radius - 0.5));
        }

        // Crisp translated typography clipped to the rounded plate, with soft drop shadow on photo glass.
        painter.setClipPath(pillPath, Qt::IntersectClip);
        painter.setFont(plate.font);
        for (std::size_t i = 0; i < plate.wrappedLines.size() && i < plate.lineRects.size(); ++i) {
            if (plate.textShadowColor.alpha() > 0) {
                painter.setPen(plate.textShadowColor);
                painter.drawText(plate.lineRects[i].translated(0.0, 1.0), plate.alignment | Qt::AlignTop, plate.wrappedLines[i]);
            }
            painter.setPen(plate.fgColor);
            painter.drawText(plate.lineRects[i], plate.alignment | Qt::AlignTop, plate.wrappedLines[i]);
        }
        painter.restore();
    }
    painter.restore();
}

QImage LiveTextLayer::translatedOverlayImage() const {
    if (!isTranslatedView() || m_base.isNull())
        return {};
    QImage layer(m_base.size(), QImage::Format_ARGB32_Premultiplied);
    layer.fill(Qt::transparent);
    QPainter p(&layer);
    paintTranslatedPlates(p, QTransform{}, 1.0);
    p.end();
    return layer;
}

void LiveTextLayer::setTranslatedView(bool translated) {
    if (!m_on || m_busy || copyOnly()) return;
    if (!translated) {
        if (m_translatedView) {
            m_translatedView = false;
            m_anchor = m_caret = m_hoveredRun = -1;
            updateModeBar();
            updateSelectionBar();
            repaintImage();
            emit stateChanged();
        }
        return;
    }
    if (!translateAvailable()) return;
    translateImage();
}

bool LiveTextLayer::isTranslateCardVisible() const {
    return m_translateCard && m_translateCard->isVisible();
}

void LiveTextLayer::closeTranslateCard() {
    ++m_translateGen;
    m_translateCancel.store(true);
    if (m_translateWorker.joinable()) m_translateWorker.join();
    m_translateCancel.store(false);
    m_translateBusy = false;
    if (m_translateCard) m_translateCard->hide();
    setFocus(Qt::ShortcutFocusReason);
}

void LiveTextLayer::copyAllTranslation() {
    if (m_translatedPlates.empty()) return;
    QStringList parts;
    for (const auto& plate : m_translatedPlates) {
        if (!plate.translatedText.trimmed().isEmpty())
            parts.push_back(plate.translatedText.trimmed());
    }
    const QString text = parts.join(QStringLiteral("\n\n"));
    if (text.isEmpty()) return;
    if (!copyTextToClipboardDetached(text)) {
        fail(uiText("Could not copy text to the clipboard"));
        return;
    }
    animate(m_copyAnimation, timing.copy, QEasingCurve::OutCubic, [this](qreal t) { m_copyPulse = .4 * (1 - t); repaintImage(); });
    toast(uiText("Translation copied"));
}

void LiveTextLayer::startModelInstall() {
    if (m_installBusy) return;
    m_installCancel.store(false);
    if (m_installWorker.joinable()) m_installWorker.join();
    m_installBusy = true;
    m_translateError.clear();
    if (m_installProgress) {
        m_installProgress->setRange(0, 100);
        m_installProgress->setValue(0);
    }
    if (m_installDetailLabel)
        m_installDetailLabel->setText(uiText("Downloading local translation model…"));
    updateTranslateCardUi();

    const TranslateConfig config = m_translateConfig;
    m_installWorker = std::jthread([this, config]() {
        std::string err;
        const bool ok = installTranslateModel(
            config,
            err,
            [this](std::uint64_t done, std::uint64_t total, std::string_view file) {
                const QString fileName = QString::fromUtf8(file.data(), static_cast<qsizetype>(file.size()));
                QMetaObject::invokeMethod(this, [this, done, total, fileName]() {
                    if (!m_installBusy) return;
                    if (m_installProgress) {
                        if (total > 0) {
                            m_installProgress->setRange(0, 100);
                            m_installProgress->setValue(static_cast<int>(std::min<std::uint64_t>(100, (done * 100) / total)));
                        } else {
                            m_installProgress->setRange(0, 0);
                        }
                    }
                    if (m_installDetailLabel) {
                        const double doneMb = static_cast<double>(done) / (1024.0 * 1024.0);
                        const double totalMb = static_cast<double>(total) / (1024.0 * 1024.0);
                        const QString msg = total > 0
                            ? QStringLiteral("%1 / %2 MB · %3").arg(doneMb, 0, 'f', 1).arg(totalMb, 0, 'f', 1).arg(fileName)
                            : fileName;
                        m_installDetailLabel->setText(msg);
                    }
                }, Qt::QueuedConnection);
            },
            &m_installCancel);
        const QString errStr = QString::fromStdString(err);
        QMetaObject::invokeMethod(this, [this, ok, errStr]() {
            finishModelInstall(ok, errStr);
        }, Qt::QueuedConnection);
    });
}

void LiveTextLayer::finishModelInstall(bool ok, const QString& error) {
    m_installBusy = false;
    const bool cancelled = m_installCancel.load();
    m_installCancel.store(false);
    if (!ok) {
        m_translateModelMissing = true;
        m_translateError = cancelled ? uiText("Download cancelled") : (error.isEmpty() ? uiText("Model download failed") : error);
        updateTranslateCardUi();
        return;
    }
    m_translateModelMissing = false;
    m_translateError.clear();
    toast(uiText("Local translation model installed"));
    if (std::exchange(m_retryImageAfterInstall, false)) {
        closeTranslateCard();
        translateImage();
    } else if (!m_translateInputText.isEmpty() && m_translateCard && m_translateCard->isVisible()) {
        startSelectionTranslation(m_translateInputText);
    } else {
        updateTranslateCardUi();
    }
}

void LiveTextLayer::fail(const QString& error) {
    turnOff(); shake(); emit feedback(error, true);
    showNotification(m_backend, uiText("OCR failed"), error);
}

void LiveTextLayer::shake() {
    animate(m_shakeAnimation, timing.shake, QEasingCurve::Linear, [this](qreal t) {
        emit iconShake(reducedMotion() ? 0 : 3 * std::sin(t * 4 * std::numbers::pi));
    }, [this] { emit iconShake(0); });
}

QRect LiveTextLayer::toastRect() const {
    return statusPillRect(m_toast).adjusted(0, -4, 0, 4);
}

void LiveTextLayer::toast(const QString& text) {
    const QRect old = toastRect(); m_toast = text; update(old.united(toastRect()));
    setAttribute(Qt::WA_TransparentForMouseEvents, !m_on); show(); raise();
    emit feedback(text, false);
    const int total = timing.toastIn + timing.toastHold + timing.toastOut;
    animate(m_toastAnimation, total, QEasingCurve::Linear, [this, total](qreal t) {
        const qreal elapsed = t * total;
        m_toastOpacity = elapsed < timing.toastIn ? outCubic(elapsed / timing.toastIn) :
                         elapsed < timing.toastIn + timing.toastHold ? 1 : 1 - outCubic((elapsed - timing.toastIn - timing.toastHold) / timing.toastOut);
        m_toastSlide = 8 * (1 - outCubic(elapsed / timing.toastIn)); update(toastRect());
    }, [this] { const QRect dirty = toastRect(); m_toast.clear(); update(dirty); if (!m_on) hide(); });
}

QString LiveTextLayer::selectedText() const {
    return m_anchor < 0 || m_caret < 0 ? QString{} : activeLayout().copiedText(m_anchor, m_caret);
}

void LiveTextLayer::selectAll() {
    m_anchor = 0; m_caret = activeLayout().text.size(); m_selecting = false;
    repaintImage(); updateSelectionBar();
}

void LiveTextLayer::clearSelection() {
    m_anchor = m_caret = -1; m_selecting = false; m_dragPending = false;
    updateSelectionBar(); repaintImage();
}

void LiveTextLayer::copySelection(bool all) {
    const auto& layout = activeLayout();
    const QString text = all ? layout.copiedText(0, layout.text.size()) : selectedText();
    if (text.isEmpty()) return;
    if (!copyTextToClipboardDetached(text)) { fail(uiText("Could not copy text to the clipboard")); return; }
    animate(m_copyAnimation, timing.copy, QEasingCurve::OutCubic, [this](qreal t) { m_copyPulse = .4 * (1 - t); repaintImage(); });
    if (all && isTranslatedView())
        toast(uiText("Translation copied"));
    else
        toast(all ? uiText("Copied %1 characters").arg(text.toUcs4().size()) : uiText("Copied"));
}

void LiveTextLayer::copyAllText() {
    if (!available() || m_base.isNull()) return;
    if (parentWidget()) setGeometry(parentWidget()->rect());
    if (m_cached) {
        if (isTranslatedView()) {
            copyAllTranslation();
            return;
        }
        const QString text = QString::fromStdString(joinOcrText(m_results.results));
        if (text.trimmed().isEmpty()) {
            shake(); toast(uiText("No text found")); return;
        }
        if (!copyTextToClipboardDetached(text)) { fail(uiText("Could not copy text to the clipboard")); return; }
        if (m_on) {
            animate(m_copyAnimation, timing.copy, QEasingCurve::OutCubic, [this](qreal t) { m_copyPulse = .4 * (1 - t); repaintImage(); });
        }
        toast(uiText("Copied %1 characters").arg(text.toUcs4().size()));
        return;
    }
    m_copyAllPending = true;
    if (m_busy) return;
    if (!m_on) {
        m_on = true; m_opacity = 1; m_anchor = m_caret = m_hoveredRun = -1;
        if (m_selectionBar) m_selectionBar->hide();
        setAttribute(Qt::WA_TransparentForMouseEvents, false);
        show(); raise(); setFocus(Qt::ShortcutFocusReason);
        emit stateChanged();
        const qreal targetDim = .15;
        const qreal startDim = m_dim;
        animate(m_dimAnimation, timing.dim, QEasingCurve::OutCubic, [this, startDim, targetDim](qreal t) { m_dim = startDim + (targetDim - startDim) * t; repaintImage(); });
    }
    m_phase = Phase::Scan; m_reveal = 0; m_busy = true; m_pendingReveal = false;
    finishScan(); startJob();
    emit stateChanged();
}

void LiveTextLayer::paintEvent(QPaintEvent*) {
    QPainter p(this); p.setRenderHint(QPainter::Antialiasing);
    QColor accent = palette().color(QPalette::Highlight);
    if (!accent.isValid() || accent.alpha() == 0) accent = QColor("#3daee9");

    auto drawStatusPill = [&](const QString& label) {
        const QRectF pill(statusPillRect(label));
        p.save();
        p.setOpacity(1.0);
        p.setBrush(QColor(22, 27, 34, 232));
        QColor borderColor = accent;
        borderColor.setAlpha(185);
        p.setPen(QPen(borderColor, 1.2));
        p.drawRoundedRect(pill, pill.height() / 2.0, pill.height() / 2.0);
        QFont statusFont = font();
        statusFont.setPixelSize(13);
        statusFont.setWeight(QFont::Medium);
        p.setFont(statusFont);
        p.setPen(QColor("#f5f7fa"));
        p.drawText(pill, Qt::AlignCenter, label);
        p.restore();
    };

    if (m_on && !m_base.isNull()) {
        const QPainterPath image = [&] { QPainterPath path; path.addRect(m_transform.mapRect(QRectF(m_base.rect()))); return path; }();
        p.setOpacity(m_opacity);

        if (isTranslatedView()) {
            // In-place Google-Lens / Live Text translated overlay view.
            paintTranslatedPlates(p, m_transform, m_opacity);
            const auto& layout = m_translatedLayout;
            if (m_hoveredRun >= 0 && m_hoveredRun < static_cast<int>(layout.runs.size())) {
                const auto area = m_transform.map(layout.runs[static_cast<std::size_t>(m_hoveredRun)].area);
                QColor hoverFill = accent;
                hoverFill.setAlpha(28);
                p.fillPath(area, hoverFill);
                QColor hoverPen = accent;
                hoverPen.setAlpha(160);
                p.setPen(QPen(hoverPen, 1.0));
                p.setBrush(Qt::NoBrush);
                p.drawPath(area);
            }
            const QPainterPath selPath = m_transform.map(layout.selection(m_anchor, m_caret));
            if (!selPath.isEmpty()) {
                QColor selected = accent;
                selected.setAlphaF(std::min(.95, .42 + m_copyPulse));
                p.fillPath(selPath, selected);
                QColor selBorder = accent;
                selBorder.setAlphaF(0.92);
                p.setPen(QPen(selBorder, 1.25, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                p.setBrush(Qt::NoBrush);
                p.drawPath(selPath);
            }
        } else {
            QPainterPath holes;
            if (m_phase != Phase::Scan) for (const auto& run : m_layout.runs) holes.addPath(m_transform.map(run.area));
            p.fillPath(image.subtracted(holes), QColor(0, 0, 0, qRound(m_dim * 255)));
            if (m_phase == Phase::Scan) {
                if (!reducedMotion()) {
                    p.save(); p.setClipPath(image);
                    const auto bounds = image.boundingRect();
                    const double diagonal = std::hypot(bounds.width(), bounds.height());
                    if (diagonal > 1.0) {
                        const QPointF direction(bounds.width() / diagonal, bounds.height() / diagonal);
                        const double width = .3 * diagonal;
                        const QPointF center = bounds.topLeft() + direction * ((diagonal + width) * m_scan - width / 2);
                        QLinearGradient gradient(center - direction * width / 2, center + direction * width / 2);
                        gradient.setColorAt(0, QColor(255, 255, 255, 0)); gradient.setColorAt(.25, QColor(255, 255, 255, 15));
                        gradient.setColorAt(.5, QColor(255, 255, 255, 46)); gradient.setColorAt(.75, QColor(255, 255, 255, 15)); gradient.setColorAt(1, QColor(255, 255, 255, 0));
                        p.fillPath(image, gradient);
                    }
                    p.restore();
                }
                drawStatusPill(uiText("Reading text..."));
            }
            const int count = static_cast<int>(m_layout.runs.size());
            const int lastRow = m_layout.runs.empty() ? 0 : m_layout.runs.back().row;
            const int stagger = std::min(timing.staggerCap, lastRow * timing.stagger);
            const qreal elapsed = m_reveal * (stagger + timing.glow);
            if (m_phase != Phase::Scan) for (int i = 0; i < count; ++i) {
                const auto& run = m_layout.runs[static_cast<std::size_t>(i)];
                const qreal delay = std::min(run.row * timing.stagger, timing.staggerCap);
                const qreal age = elapsed - delay;
                const bool revealing = m_phase == Phase::Reveal;
                const qreal alpha = revealing ? outCubic(age / timing.reveal) : 1;
                const qreal glow = !revealing ? .60 : age < 0 ? 0 : age < timing.glow / 2 ? .95 * outCubic(age / (timing.glow / 2.0)) : .95 - .35 * outCubic((age - timing.glow / 2.0) / (timing.glow / 2.0));
                auto area = m_transform.map(run.area);
                if (revealing) p.fillPath(area, QColor(0, 0, 0, qRound(255 * m_dim * (1 - alpha))));
                const QPointF center = polygonCentroid(area);
                QTransform scale; scale.translate(center.x(), center.y()); scale.scale(.97 + .03 * alpha, .97 + .03 * alpha); scale.translate(-center.x(), -center.y());
                area = scale.map(area);

                const bool hovered = (i == m_hoveredRun);
                QColor pillFill = accent;
                pillFill.setAlpha(qRound((hovered ? 46 : 26) * alpha));
                p.fillPath(area, pillFill);

                QColor outline = accent;
                outline.setAlpha(qRound((hovered ? 225 : 165 * glow) * alpha));
                p.setPen(QPen(outline, hovered ? 1.5 : 1.0, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                p.setBrush(Qt::NoBrush);
                p.drawPath(area);

                const QPointF u0 = scale.map(m_transform.map(run.fromUnit.map(QPointF(0, 1))));
                const QPointF u1 = scale.map(m_transform.map(run.fromUnit.map(QPointF(1, 1))));
                QColor underline = accent;
                underline.setAlpha(qRound((hovered ? 235 : 150) * alpha));
                p.setPen(QPen(underline, hovered ? 2.0 : 1.5, Qt::SolidLine, Qt::RoundCap));
                p.drawLine(QLineF(u0, u1));
            }
            const QPainterPath selPath = m_transform.map(m_layout.selection(m_anchor, m_caret));
            if (!selPath.isEmpty()) {
                QColor selected = accent;
                selected.setAlphaF(std::min(.95, .42 + m_copyPulse));
                p.fillPath(selPath, selected);
                QColor selBorder = accent;
                selBorder.setAlphaF(0.92);
                p.setPen(QPen(selBorder, 1.25, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
                p.setBrush(Qt::NoBrush);
                p.drawPath(selPath);
            }
        }

        if (m_imageTranslateBusy) {
            drawStatusPill(translatingStatusText());
        }
    }
    if (!m_toast.isEmpty()) {
        p.save();
        p.setOpacity(m_toastOpacity);
        QRectF pill = toastRect().adjusted(0, 4, 0, -4);
        pill.translate(0, m_toastSlide);
        const bool dark = palette().color(QPalette::Window).lightness() < 128;
        QColor background = dark ? QColor(24, 30, 38, 238) : QColor(250, 252, 255, 242);
        QColor border = accent;
        border.setAlpha(160);
        p.setPen(QPen(border, 1.0));
        p.setBrush(background);
        p.drawRoundedRect(pill, pill.height() / 2, pill.height() / 2);
        p.setPen(palette().color(QPalette::WindowText));
        QFont toastFont = font();
        toastFont.setPixelSize(13);
        toastFont.setWeight(QFont::Medium);
        p.setFont(toastFont);
        p.drawText(pill, Qt::AlignCenter, m_toast);
        p.restore();
    }
}

bool LiveTextLayer::eventFilter(QObject* object, QEvent* event) {
    if (object == m_translateOutput) {
        if (event->type() == QEvent::ShortcutOverride) {
            auto* key = static_cast<QKeyEvent*>(event);
            if (key->matches(QKeySequence::Copy) || key->matches(QKeySequence::SelectAll) ||
                key->key() == Qt::Key_Escape) {
                event->accept();
                return true;
            }
        } else if (event->type() == QEvent::KeyPress) {
            auto* key = static_cast<QKeyEvent*>(event);
            if (key->matches(QKeySequence::Copy)) {
                const QString selected = m_translateOutput->textCursor().hasSelection()
                    ? m_translateOutput->textCursor().selectedText().replace(QChar(0x2029), QLatin1Char('\n'))
                    : m_translateOutputText;
                if (!selected.isEmpty() && copyTextToClipboardDetached(selected))
                    toast(uiText(m_translateOutput->textCursor().hasSelection() ? "Copied" : "Translation copied"));
                event->accept();
                return true;
            }
            if (key->key() == Qt::Key_Escape) {
                closeTranslateCard();
                setFocus(Qt::ShortcutFocusReason);
                event->accept();
                return true;
            }
        }
    }
    if (object == m_translateBadge) {
        if (event->type() == QEvent::MouseButtonPress ||
            event->type() == QEvent::MouseButtonDblClick ||
            event->type() == QEvent::MouseMove) {
            event->accept();
            return true;
        }
        if (event->type() == QEvent::MouseButtonRelease) {
            auto* mouse = static_cast<QMouseEvent*>(event);
            if (mouse->button() == Qt::LeftButton && m_translateBadge->rect().contains(mouse->position().toPoint())) {
                toggleTranslateEngine();
            }
            event->accept();
            return true;
        }
    }
    if (object == parentWidget() && event->type() == QEvent::Resize) {
        setGeometry(parentWidget()->rect());
        updateModeBar();
        updateSelectionBar();
        if (m_translateCard && m_translateCard->isVisible())
            positionTranslateCard();
    }
    if (object == parentWidget() && m_on && (event->type() == QEvent::TouchBegin || event->type() == QEvent::TouchUpdate ||
        event->type() == QEvent::TouchEnd || event->type() == QEvent::TouchCancel)) {
        event->accept(); return true; // Never let touch gestures draw through the text layer.
    }
    return QWidget::eventFilter(object, event);
}

void LiveTextLayer::changeEvent(QEvent* event) {
    QWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange)
        styleFloatingControls();
    else if (event->type() == QEvent::LanguageChange)
        retranslateControls();
}

void LiveTextLayer::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    updateModeBar();
    updateSelectionBar();
    if (m_translateCard && m_translateCard->isVisible())
        positionTranslateCard();
}

void LiveTextLayer::leaveEvent(QEvent* event) {
    QWidget::leaveEvent(event);
    if (m_hoveredRun != -1) {
        m_hoveredRun = -1;
        repaintImage();
    }
    if (!m_selecting)
        setCursor(Qt::ArrowCursor);
}

bool LiveTextLayer::event(QEvent* event) {
    if (event->type() == QEvent::ShortcutOverride && m_on) {
        auto* key = static_cast<QKeyEvent*>(event);
        const bool outputHasSelection = m_translateOutput && m_translateOutput->hasFocus() && m_translateOutput->textCursor().hasSelection();
        if (!outputHasSelection && (key->matches(QKeySequence::Copy) || key->matches(QKeySequence::SelectAll))) {
            event->accept(); return true;
        }
        if (key->key() == Qt::Key_Escape) {
            event->accept(); return true;
        }
        if (translateAvailable() && key->key() == Qt::Key_T) {
            if ((key->modifiers() == Qt::NoModifier && hasSelection()) || key->modifiers() == Qt::ShiftModifier) {
                event->accept(); return true;
            }
        }
    }
    return QWidget::event(event);
}

void LiveTextLayer::forward(QEvent* event) { QApplication::sendEvent(parentWidget(), event); }

void LiveTextLayer::mousePressEvent(QMouseEvent* event) {
    setFocus(Qt::MouseFocusReason);
    if (m_modeBarExpanded)
        setModeBarExpanded(false);
    if (event->button() == Qt::MiddleButton || (m_space && event->button() == Qt::LeftButton)) { m_panning = true; forward(event); return; }
    if (event->button() != Qt::LeftButton) { event->accept(); return; }
    const auto& layout = activeLayout();
    const QPointF point = m_transform.inverted().map(event->position());
    const double tolerance = 14.0 / std::max(.001, std::hypot(m_transform.m11(), m_transform.m12()));
    const int offset = layout.hit(point, tolerance);
    if (m_clickClock.isValid() && m_clickClock.elapsed() < QApplication::doubleClickInterval() && QLineF(m_clickPosition, event->position()).length() < QApplication::startDragDistance()) {
        const auto [begin, end] = layout.lineAt(offset);
        m_anchor = begin; m_caret = end; m_selecting = false; m_dragPending = false; m_clickClock.invalidate();
        updateSelectionBar();
    } else if (offset >= 0) {
        m_anchor = m_caret = offset; m_selecting = true; m_dragPending = false;
        if (m_selectionBar) m_selectionBar->hide();
    } else {
        m_anchor = m_caret = -1; m_selecting = false;
        m_dragPending = imageRect().contains(event->position().toPoint()) && !layout.runs.empty();
        m_dragStartPos = event->position();
        if (m_selectionBar) m_selectionBar->hide();
    }
    repaintImage(); event->accept();
}

void LiveTextLayer::mouseMoveEvent(QMouseEvent* event) {
    if (m_panning) { forward(event); return; }
    const auto& layout = activeLayout();
    const QPointF point = m_transform.inverted().map(event->position());
    const int newHover = runIndexAt(point);
    const bool overText = newHover >= 0 || layout.contains(point);
    setCursor((overText || m_selecting) ? Qt::IBeamCursor : Qt::ArrowCursor);
    bool dirty = false;
    if (newHover != m_hoveredRun) { m_hoveredRun = newHover; dirty = true; }
    if (m_dragPending && !m_selecting && QLineF(m_dragStartPos, event->position()).length() >= 3.0) {
        const double tolerance = 18.0 / std::max(.001, std::hypot(m_transform.m11(), m_transform.m12()));
        const int hitOffset = layout.hit(point, tolerance);
        if (hitOffset >= 0) {
            m_anchor = layout.hit(m_transform.inverted().map(m_dragStartPos), 0, true);
            m_caret = hitOffset;
            m_selecting = true;
            m_dragPending = false;
            dirty = true;
        }
    }
    if (m_selecting) {
        m_caret = layout.hit(point, 0, true);
        dirty = true;
    }
    if (dirty) repaintImage();
    event->accept();
}

void LiveTextLayer::mouseReleaseEvent(QMouseEvent* event) {
    if (m_panning) { m_panning = false; forward(event); return; }
    m_dragPending = false;
    if (m_selecting) {
        m_caret = activeLayout().hit(m_transform.inverted().map(event->position()), 0, true);
        m_selecting = false;
        repaintImage();
    }
    updateSelectionBar();
    event->accept();
}

void LiveTextLayer::mouseDoubleClickEvent(QMouseEvent* event) {
    const auto [begin, end] = activeLayout().wordAt(m_transform.inverted().map(event->position()));
    if (begin >= 0) {
        m_anchor = begin; m_caret = end; m_clickClock.start(); m_clickPosition = event->position();
    }
    m_selecting = false; m_dragPending = false;
    repaintImage(); updateSelectionBar(); event->accept();
}

void LiveTextLayer::wheelEvent(QWheelEvent* event) {
    if (event->modifiers() & Qt::ControlModifier) forward(event);
    else event->accept(); // Plain scrolling must not start a new scrolling capture.
}

void LiveTextLayer::keyPressEvent(QKeyEvent* event) {
    if (event->matches(QKeySequence::Copy)) {
        if (m_translateOutput && m_translateOutput->hasFocus() && m_translateOutput->textCursor().hasSelection()) {
            const QString selected = m_translateOutput->textCursor().selectedText().replace(QChar(0x2029), QLatin1Char('\n'));
            if (!selected.isEmpty() && copyTextToClipboardDetached(selected))
                toast(uiText("Copied"));
        } else if (hasSelection()) {
            copySelection(false);
        } else if (isTranslateCardVisible() && !m_translateOutputText.isEmpty()) {
            if (copyTextToClipboardDetached(m_translateOutputText))
                toast(uiText("Translation copied"));
        }
    } else if (event->matches(QKeySequence::SelectAll)) {
        selectAll();
    } else if (translateAvailable() && event->key() == Qt::Key_T && event->modifiers() == Qt::NoModifier && hasSelection()) {
        translateSelection();
    } else if (translateAvailable() && event->key() == Qt::Key_T && event->modifiers() == Qt::ShiftModifier) {
        setTranslatedView(!m_translatedView);
    } else if (event->key() == Qt::Key_Space) {
        m_space = true; forward(event);
    } else if (event->key() == Qt::Key_Escape) {
        if (isTranslateCardVisible()) closeTranslateCard();
        else if (m_modeBarExpanded) setModeBarExpanded(false);
        else if (hasSelection()) clearSelection();
        else turnOff();
    }
    // No drawing or deletion keys pass into the annotation canvas.
    event->accept();
}

void LiveTextLayer::keyReleaseEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Space) { m_space = false; forward(event); }
    event->accept();
}

void LiveTextLayer::contextMenuEvent(QContextMenuEvent* event) {
    auto* menu = new QMenu(this); menu->setAttribute(Qt::WA_DeleteOnClose);
    const bool hasSel = !selectedText().isEmpty();
    menu->addAction(uiText("Copy"), this, [this] { copySelection(); })->setEnabled(hasSel);
    if (translateAvailable()) {
        menu->addAction(uiText("Translate"), this, &LiveTextLayer::translateSelection)->setEnabled(hasSel);
        menu->addAction(isTranslatedView() ? uiText("Original") : uiText("Translate image"),
                        this, [this] { setTranslatedView(!isTranslatedView()); })->setEnabled(!m_layout.blocks.empty());
    }
    menu->addAction(isTranslatedView() ? uiText("Copy all translation") : uiText("Copy all text"),
                    this, [this] { if (isTranslatedView()) copyAllTranslation(); else copySelection(true); })
        ->setEnabled(!activeLayout().text.isEmpty());
    menu->addAction(uiText("Select all"), this, &LiveTextLayer::selectAll)->setEnabled(!activeLayout().text.isEmpty());
    menu->popup(event->globalPos()); event->accept();
}

} // namespace hyprcapture::ui
