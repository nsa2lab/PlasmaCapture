#include "ui/live_text_layout.hpp"
#include "shared/ocr_refine.hpp"
#include <QPolygonF>
#include <QTextBoundaryFinder>
#include <algorithm>
#include <cmath>
#include <limits>
#include <iterator>

namespace hyprcapture::ui {
namespace {
double distance(QPointF p, const QPainterPath& path) {
    if (path.contains(p)) return 0;
    double best = std::numeric_limits<double>::max();
    for (const auto& polygon : path.toSubpathPolygons()) for (int i = 0; i < polygon.size(); ++i) {
        const QPointF a = polygon[i], v = polygon[(i + 1) % polygon.size()] - a;
        const double length2 = QPointF::dotProduct(v, v);
        const double t = length2 ? std::clamp(QPointF::dotProduct(p - a, v) / length2, 0.0, 1.0) : 0;
        const QPointF delta = p - a - t * v;
        best = std::min(best, std::hypot(delta.x(), delta.y()));
    }
    return best;
}

bool isCjkLetterOrNumber(QStringView text, int index) {
    char32_t cp = text[index].unicode();
    if (QChar::isHighSurrogate(cp) && index + 1 < text.size() && text[index + 1].isLowSurrogate())
        cp = QChar::surrogateToUcs4(text[index], text[index + 1]);
    if (!QChar::isLetterOrNumber(cp)) return false;
    switch (QChar::script(cp)) {
        case QChar::Script_Han:
        case QChar::Script_Hiragana:
        case QChar::Script_Katakana:
        case QChar::Script_Hangul:
        case QChar::Script_Bopomofo:
            return true;
        default:
            return false;
    }
}

bool endsWithTerminalPunctuation(QStringView text) {
    QStringView trimmed = text.trimmed();
    while (!trimmed.isEmpty()) {
        const QChar tail = trimmed.back();
        if (tail == QLatin1Char('"') || tail == QLatin1Char('\'') || tail == QLatin1Char(')') ||
            tail == QLatin1Char(']') || tail == QChar(0x201D) || tail == QChar(0x2019) || tail == QChar(0x00BB)) {
            trimmed.chop(1);
            continue;
        }
        break;
    }
    if (trimmed.isEmpty())
        return false;
    const QChar last = trimmed.back();
    return last == QLatin1Char('.') || last == QLatin1Char('!') || last == QLatin1Char('?') ||
           last == QLatin1Char(':') || last == QLatin1Char(';') || last == QChar(0x2026) ||
           last == QChar(0x3002) || last == QChar(0xFF01) || last == QChar(0xFF1F);
}

bool startsWithContinuation(QStringView text) {
    const QStringView trimmed = text.trimmed();
    if (trimmed.isEmpty())
        return false;
    const QChar first = trimmed.front();
    return first.isLower() || first == QLatin1Char(',') || first == QLatin1Char(';') || first == QLatin1Char(')');
}

bool startsWithListMarker(QStringView text) {
    const QStringView trimmed = text.trimmed();
    if (trimmed.isEmpty())
        return false;
    const QChar first = trimmed.front();
    if (first == QChar(0x2022) || first == QChar(0x25E6) || first == QChar(0x25AA) ||
        first == QLatin1Char('-') || first == QLatin1Char('*')) {
        return trimmed.size() >= 2 && trimmed[1].isSpace();
    }
    int i = 0;
    while (i < trimmed.size() && i < 3 && trimmed[i].isDigit())
        ++i;
    if (i > 0 && i + 1 < trimmed.size() && (trimmed[i] == QLatin1Char('.') || trimmed[i] == QLatin1Char(')')) &&
        trimmed[i + 1].isSpace()) {
        return true;
    }
    return false;
}

}

void LiveTextLayout::setResults(const std::vector<OcrResult>& results) {
    text.clear(); runs.clear(); blocks.clear(); m_copyRows.clear();
    int rowIndex = 0;
    const auto copy = ocrCopyText(results);
    for (const auto& copyRow : copy.rows) {
        const auto& row = copyRow.results;
        if (!text.isEmpty()) text += '\n';
        const int rowBegin = text.size();
        std::string_view previous;
        for (const auto index : row) {
            const auto& result = results[index];
            text += QString::fromStdString(ocrTextSeparator(previous, result.text));
            previous = result.text;
            const QString value = QString::fromStdString(result.text);
            const int begin = text.size(); text += value;
            if (result.poly.size() < 3) continue;
            QPolygonF polygon;
            for (const auto p : result.poly) polygon << QPointF(p.x, p.y);
            QPainterPath area; area.addPolygon(polygon); area.closeSubpath();
            // Pick the longest edge (preferring near-horizontal) as a resilient affine basis
            // so tilted or multi-vertex scene-text polygons are never dropped.
            QPointF origin = polygon[0];
            QPointF bestEdge;
            double bestLen = 0.0;
            for (int e = 0; e < polygon.size(); ++e) {
                const QPointF a = polygon[e];
                const QPointF b = polygon[(e + 1) % polygon.size()];
                const QPointF diff = b - a;
                const double len = std::hypot(diff.x(), diff.y());
                if (len > bestLen) {
                    bestLen = len;
                    origin = a;
                    bestEdge = diff;
                }
            }
            if (bestLen < 1e-6) continue;
            if (bestEdge.x() < 0 && std::abs(bestEdge.x()) >= std::abs(bestEdge.y())) {
                origin = origin + bestEdge;
                bestEdge = -bestEdge;
            }
            const QPointF u = bestEdge / bestLen, v(-u.y(), u.x());
            double left = 0, right = bestLen, top = 0, bottom = 0;
            for (const auto p : polygon) {
                const auto d = p - origin;
                const double x = QPointF::dotProduct(d, u), y = QPointF::dotProduct(d, v);
                left = std::min(left, x); right = std::max(right, x);
                top = std::min(top, y); bottom = std::max(bottom, y);
            }
            const auto at = origin + left * u + top * v;
            const auto dx = (right - left) * u, dy = (bottom - top) * v;
            if (bottom - top < 1e-6) continue;
            QTransform transform(dx.x(), dx.y(), dy.x(), dy.y(), at.x(), at.y());
            if (!transform.isInvertible()) continue;
            if (const auto quad = ocrReadingQuad(result.poly)) {
                QPolygonF reading;
                for (const auto p : *quad) reading << QPointF(p.x, p.y);
                const QPolygonF unit{QPointF(0,0), QPointF(1,0), QPointF(1,1), QPointF(0,1)};
                QTransform quadTransform;
                if (QTransform::quadToQuad(unit, reading, quadTransform) && quadTransform.isInvertible())
                    transform = quadTransform;
            }
            Run run{begin, int(text.size()), rowIndex, area, transform, {}, {}};
            std::vector<std::pair<int, double>> boundaries{{0, 0}};
            QTextBoundaryFinder finder(QTextBoundaryFinder::Grapheme, value);
            double total = 0;
            int last = 0;
            for (int next = finder.toNextBoundary(); next >= 0; next = finder.toNextBoundary()) {
                const auto codepoints = value.mid(last, next - last).toUcs4();
                total += !codepoints.empty() && ocrWideCharacter(codepoints.front()) ? 1.0 : .5;
                boundaries.push_back({next, total}); last = next;
            }
            if (total > 0) for (auto& boundary : boundaries) boundary.second /= total;
            std::vector<std::pair<double, double>> intervals;
            for (std::size_t i = 1; i < boundaries.size(); ++i)
                intervals.emplace_back(boundaries[i - 1].second, boundaries[i].second);
            if (!result.words.empty()) {
                const auto ranges = ocrWordRanges(result.text, result.words);
                const auto inverse = transform.inverted();
                struct Span { std::size_t first, last; double left, right; };
                std::vector<Span> spans;
                double previous = 0;
                std::size_t byteCursor = 0;
                int utf16Cursor = 0;
                if (ranges) for (std::size_t i = 0; i < ranges->size(); ++i) {
                    const auto [start, end] = (*ranges)[i];
                    const int first = utf16Cursor + QString::fromUtf8(result.text.data() + byteCursor, start - byteCursor).size();
                    const int last = first + QString::fromUtf8(result.text.data() + start, end - start).size();
                    byteCursor = end; utf16Cursor = last;
                    const auto beginIt = std::ranges::lower_bound(boundaries, first, {}, &std::pair<int, double>::first);
                    const auto endIt = std::ranges::lower_bound(boundaries, last, {}, &std::pair<int, double>::first);
                    if (beginIt == boundaries.end() || endIt == boundaries.end() || beginIt->first != first ||
                        endIt->first != last || result.words[i].poly.empty()) {
                        spans.clear(); break; // Never split a grapheme for bad metadata.
                    }
                    double lo = 1, hi = 0;
                    for (const auto p : result.words[i].poly) {
                        const double x = inverse.map(QPointF(p.x, p.y)).x();
                        lo = std::min(lo, x); hi = std::max(hi, x);
                    }
                    lo = std::clamp(lo, previous, 1.0);
                    hi = std::clamp(hi, lo, 1.0);
                    spans.push_back({std::size_t(beginIt - boundaries.begin()), std::size_t(endIt - boundaries.begin()), lo, hi});
                    previous = hi;
                }
                auto distribute = [&](std::size_t first, std::size_t last, double lo, double hi) {
                    const double weight = boundaries[last].second - boundaries[first].second;
                    if (weight <= 0) return;
                    for (auto i = first; i < last; ++i)
                        intervals[i] = {lo + (hi - lo) * (boundaries[i].second - boundaries[first].second) / weight,
                                        lo + (hi - lo) * (boundaries[i + 1].second - boundaries[first].second) / weight};
                };
                if (!spans.empty()) {
                    std::size_t cursor = 0;
                    previous = 0;
                    for (const auto& span : spans) {
                        distribute(cursor, span.first, previous, span.left);
                        distribute(span.first, span.last, span.left, span.right);
                        if (span.left < span.right)
                            run.words.push_back({begin + boundaries[span.first].first, begin + boundaries[span.last].first,
                                                 span.left, span.right});
                        cursor = span.last; previous = span.right;
                    }
                    distribute(cursor, intervals.size(), previous, 1);
                }
            }
            if (total > 0) for (std::size_t i = 1; i < boundaries.size(); ++i) {
                const auto [x, end] = intervals[i - 1];
                QPainterPath cell;
                cell.addPolygon(transform.map(QPolygonF(QRectF(x, 0, end - x, 1))));
                cell.closeSubpath();
                run.glyphs.push_back({begin + boundaries[i - 1].first, begin + boundaries[i].first,
                                     cell, x, end});
            }
            runs.push_back(std::move(run));
        }
        m_copyRows.push_back({rowBegin, int(text.size()), QString::fromStdString(copyRow.prefix), QString::fromStdString(copyRow.separator)});
        ++rowIndex;
    }

    // Build coherent visual paragraph/text blocks for full-image translation overlays.
    struct RowSegment {
        QRectF rect;
        QString text;
        double lineHeight = 0;
        int row = 0;
        QString trailingSeparator;
        std::vector<int> runIndices;
    };
    std::vector<RowSegment> segments;
    for (int r = 0; r < static_cast<int>(m_copyRows.size()); ++r) {
        std::vector<int> rowRuns;
        for (int i = 0; i < static_cast<int>(runs.size()); ++i) {
            if (runs[i].row == r)
                rowRuns.push_back(i);
        }
        if (rowRuns.empty())
            continue;
        std::ranges::sort(rowRuns, [&](int a, int b) {
            return runs[a].area.boundingRect().left() < runs[b].area.boundingRect().left();
        });
        const QString rowSep = m_copyRows[static_cast<std::size_t>(r)].separator;
        RowSegment current;
        current.row = r;
        current.trailingSeparator = rowSep;
        for (std::size_t k = 0; k < rowRuns.size(); ++k) {
            const int runIdx = rowRuns[k];
            const auto& run = runs[static_cast<std::size_t>(runIdx)];
            const QRectF bounds = run.area.boundingRect();
            const QString runText = text.mid(run.begin, run.end - run.begin).trimmed();
            if (runText.isEmpty() || bounds.width() < 1.0 || bounds.height() < 1.0)
                continue;
            // Measure true oriented visual height along the quad's short axis so slightly tilted
            // scene-text quads don't inflate font height via their axis-aligned bounding box.
            const QPointF topMid = run.fromUnit.map(QPointF(0.5, 0.0));
            const QPointF botMid = run.fromUnit.map(QPointF(0.5, 1.0));
            const double orientedH = std::hypot(botMid.x() - topMid.x(), botMid.y() - topMid.y());
            const double visualH = (orientedH >= 4.0) ? std::min(bounds.height(), orientedH) : bounds.height();
            if (!current.runIndices.empty()) {
                const double hGap = bounds.left() - current.rect.right();
                const double avgH = std::max(1.0, (current.lineHeight + visualH) * 0.5);
                if (hGap > std::max(36.0, 2.5 * avgH)) {
                    segments.push_back(std::move(current));
                    current = RowSegment{};
                    current.row = r;
                    current.trailingSeparator = rowSep;
                }
            }
            if (current.runIndices.empty()) {
                current.rect = bounds;
                current.text = runText;
                current.lineHeight = visualH;
            } else {
                current.rect = current.rect.united(bounds);
                current.text += QLatin1Char(' ') + runText;
                current.lineHeight = (current.lineHeight * static_cast<double>(current.runIndices.size()) + visualH) /
                                     static_cast<double>(current.runIndices.size() + 1);
            }
            current.runIndices.push_back(runIdx);
        }
        if (!current.runIndices.empty())
            segments.push_back(std::move(current));
    }

    struct PendingBlock {
        Block block;
        QRectF lastLineRect;
        double lastLineHeight = 0;
        QString trailingSep;
        int lineCount = 1;
    };
    std::vector<PendingBlock> pending;
    for (const auto& seg : segments) {
        int bestIdx = -1;
        double bestGap = std::numeric_limits<double>::max();
        for (int idx = static_cast<int>(pending.size()) - 1; idx >= 0; --idx) {
            const auto& cand = pending[static_cast<std::size_t>(idx)];
            if (cand.block.lastRow >= seg.row)
                continue;
            const double avgH = std::max(1.0, (cand.lastLineHeight + seg.lineHeight) * 0.5);
            const double hOverlap = std::min(cand.block.rect.right(), seg.rect.right()) -
                                    std::max(cand.block.rect.left(), seg.rect.left());
            const double leftDelta = std::abs(seg.rect.left() - cand.block.rect.left());
            const double centerDelta = std::abs(seg.rect.center().x() - cand.block.rect.center().x());
            const bool aligned =
                (leftDelta <= std::max(48.0, 3.2 * avgH) && (hOverlap > 0.0 || leftDelta <= std::max(24.0, 1.5 * avgH))) ||
                (hOverlap > 0.0 && centerDelta <= std::max(24.0, 1.5 * avgH));
            if (!aligned)
                continue;
            const double vGap = seg.rect.top() - cand.lastLineRect.bottom();
            if (vGap < -avgH * 0.5)
                continue;
            if (vGap < bestGap) {
                bestGap = vGap;
                bestIdx = idx;
            }
        }

        bool merged = false;
        if (bestIdx >= 0) {
            auto& prev = pending[static_cast<std::size_t>(bestIdx)];
            const double avgH = std::max(1.0, (prev.lastLineHeight + seg.lineHeight) * 0.5);
            const double minH = std::max(1.0, std::min(prev.lastLineHeight, seg.lineHeight));
            const double maxH = std::max(prev.lastLineHeight, seg.lineHeight);
            const double vGap = bestGap;

            const bool prevTerminal = endsWithTerminalPunctuation(prev.block.text);
            const bool continuation = !prevTerminal && startsWithContinuation(seg.text);
            const bool listItem = startsWithListMarker(seg.text);
            const bool strongBreak = (prev.trailingSep == QLatin1String("\n\n"));

            // Keep headings (single line noticeably taller than body text, or noticeably shorter than
            // the non-continuation body line right below it) as their own separate block.
            const bool looksLikeHeading =
                prev.lineCount == 1 && !continuation &&
                (prev.lastLineHeight > seg.lineHeight * 1.22 ||
                 (!prevTerminal && prev.lastLineRect.width() < seg.rect.width() * 0.72));

            bool canMerge = !looksLikeHeading && !listItem && (maxH <= 1.45 * minH);
            if (canMerge) {
                if (continuation) {
                    // Wrapped continuation of an unfinished sentence: allow loose UI/web line-spacing
                    // even if another column triggered an OCR paragraph separator.
                    canMerge = (vGap <= std::max(24.0, 1.85 * avgH));
                } else if (strongBreak) {
                    canMerge = false;
                } else if (!prevTerminal) {
                    canMerge = (vGap <= std::max(20.0, 1.45 * avgH));
                } else {
                    // Complete sentence followed by another same-font body line in the same paragraph/card.
                    canMerge = (vGap <= std::max(22.0, 1.60 * avgH));
                }
            }

            if (canMerge) {
                const QString joiner = prevTerminal ? QStringLiteral("\n") : QStringLiteral(" ");
                prev.block.text += joiner + seg.text;
                prev.block.rect = prev.block.rect.united(seg.rect);
                prev.block.tightUnionRect = prev.block.tightUnionRect.united(seg.rect);
                prev.block.avgLineHeight = (prev.block.avgLineHeight * prev.lineCount + seg.lineHeight) /
                                           static_cast<double>(prev.lineCount + 1);
                prev.block.lastRow = seg.row;
                prev.block.lines.push_back({seg.rect, seg.text, seg.lineHeight});
                prev.lastLineRect = seg.rect;
                prev.lastLineHeight = seg.lineHeight;
                prev.lineCount += 1;
                prev.block.lineCount = prev.lineCount;
                prev.trailingSep = seg.trailingSeparator;
                prev.block.runIndices.insert(prev.block.runIndices.end(), seg.runIndices.begin(), seg.runIndices.end());
                merged = true;
            }
        }
        if (!merged) {
            PendingBlock pb;
            pb.block.rect = seg.rect;
            pb.block.tightUnionRect = seg.rect;
            pb.block.text = seg.text;
            pb.block.avgLineHeight = seg.lineHeight;
            pb.block.lineCount = 1;
            pb.block.firstRow = seg.row;
            pb.block.lastRow = seg.row;
            pb.block.lines.push_back({seg.rect, seg.text, seg.lineHeight});
            pb.block.runIndices = seg.runIndices;
            pb.lastLineRect = seg.rect;
            pb.lastLineHeight = seg.lineHeight;
            pb.trailingSep = seg.trailingSeparator;
            pending.push_back(std::move(pb));
        }
    }
    blocks.reserve(pending.size());
    for (auto& pb : pending) {
        // Compute tight union across every raw run box and actual vertical top-to-top line rhythm.
        QRectF tight;
        for (int runIdx : pb.block.runIndices) {
            if (runIdx >= 0 && runIdx < static_cast<int>(runs.size())) {
                const QRectF rb = runs[static_cast<std::size_t>(runIdx)].area.boundingRect();
                tight = tight.isEmpty() ? rb : tight.united(rb);
            }
        }
        if (!tight.isEmpty())
            pb.block.tightUnionRect = tight;
        pb.block.lineCount = static_cast<int>(pb.block.lines.size());
        if (pb.block.lines.size() >= 2) {
            double stepSum = 0.0;
            int stepCount = 0;
            for (std::size_t k = 1; k < pb.block.lines.size(); ++k) {
                const double step = pb.block.lines[k].rect.top() - pb.block.lines[k - 1].rect.top();
                if (step > 1.0) {
                    stepSum += step;
                    ++stepCount;
                }
            }
            if (stepCount > 0)
                pb.block.lineStep = stepSum / static_cast<double>(stepCount);
        }
        blocks.push_back(std::move(pb.block));
    }
}

QString LiveTextLayout::copiedText(int anchor, int caret) const {
    if (anchor < 0 || caret < 0) return {};
    const int begin=std::clamp(std::min(anchor,caret),0,int(text.size()));
    const int end=std::clamp(std::max(anchor,caret),0,int(text.size()));
    bool crossed=false;
    for (std::size_t i=0;i+1<m_copyRows.size();++i) crossed|=m_copyRows[i].end>=begin&&m_copyRows[i].end<end;
    if (!crossed) return text.mid(begin,end-begin);
    QString out;
    for (std::size_t i=0;i<m_copyRows.size();++i) {
        const auto& row=m_copyRows[i];
        const int left=std::max(begin,row.begin),right=std::min(end,row.end);
        if (right>left) {
            if (left==row.begin) out+=row.prefix;
            out+=text.mid(left,right-left);
        }
        if (i+1<m_copyRows.size()&&row.end>=begin&&row.end<end) out+=row.separator;
    }
    return out;
}

int LiveTextLayout::hit(QPointF point, double tolerance, bool nearest) const {
    const Run* target = nullptr;
    double closest = std::numeric_limits<double>::max();
    for (const auto& run : runs) {
        const double d = distance(point, run.area);
        if (d < closest) { closest = d; target = &run; }
    }
    if (!target || (!nearest && closest > tolerance)) return -1;
    const double x = target->fromUnit.inverted().map(point).x();
    if (x <= 0) return target->begin;
    if (x >= 1) return target->end;
    // Pointer placement uses stored unit-space boundaries, never painted paths
    // (a rotated path's bounding box is not its glyph interval).
    for (const auto& glyph : target->glyphs) {
        if (x < (glyph.x0 + glyph.x1) / 2) return glyph.begin;
    }
    return target->end;
}
bool LiveTextLayout::contains(QPointF point) const {
    return std::ranges::any_of(runs, [&](const auto& run) { return run.area.contains(point); });
}
std::pair<int,int> LiveTextLayout::wordAt(QPointF point) const {
    for (const auto& run : runs) {
        if (!run.area.contains(point)) continue;
        const double x = run.fromUnit.inverted().map(point).x();
        // Use the glyph under the pointer rather than the nearest caret.
        auto glyph = std::ranges::find_if(run.glyphs, [x](const auto& cell) {
            return x >= cell.x0 && x < cell.x1;
        });
        if (glyph == run.glyphs.end()) break;
        if (text[glyph->begin].isSpace() && glyph != run.glyphs.begin())
            --glyph;

        for (const auto& word : run.words) {
            if (word.begin <= glyph->begin && glyph->end <= word.end &&
                (word.begin < glyph->begin || glyph->end < word.end))
                return {word.begin, word.end};
        }

        // OCR may return character boxes, and Qt may split Han text at every
        // character. Keep adjacent CJK text together when no word box applies.
        if (isCjkLetterOrNumber(text, glyph->begin)) {
            auto first = glyph;
            auto last = std::next(glyph);
            while (first != run.glyphs.begin() && isCjkLetterOrNumber(text, std::prev(first)->begin))
                --first;
            while (last != run.glyphs.end() && isCjkLetterOrNumber(text, last->begin))
                ++last;
            return {first->begin, std::prev(last)->end};
        }

        const QStringView value = QStringView(text).mid(run.begin, run.end - run.begin);
        QTextBoundaryFinder finder(QTextBoundaryFinder::Word, value);
        finder.setPosition(glyph->begin - run.begin);
        if (!finder.isAtBoundary()) finder.toPreviousBoundary();
        const int start = finder.position();
        const auto reasons = finder.boundaryReasons();
        const int end = finder.toNextBoundary();
        if (reasons.testFlag(QTextBoundaryFinder::StartOfItem) && end >= 0)
            return {run.begin + start, run.begin + end};
        return {glyph->begin, glyph->end};
    }
    return {-1, -1};
}
std::pair<int,int> LiveTextLayout::lineAt(int position) const {
    int row = -1;
    for (const auto& run : runs) if (position >= run.begin && position <= run.end) { row = run.row; break; }
    int begin = text.size(), end = 0;
    for (const auto& run : runs) if (run.row == row) { begin = std::min(begin, run.begin); end = std::max(end, run.end); }
    return begin <= end ? std::pair{begin, end} : std::pair{0, 0};
}
QPainterPath LiveTextLayout::selection(int anchor, int caret) const {
    QPainterPath selected;
    selected.setFillRule(Qt::WindingFill);
    if (anchor < 0 || caret < 0) return selected;
    const int begin = std::min(anchor, caret), end = std::max(anchor, caret);
    for (const auto& run : runs) {
        const Glyph* first = nullptr;
        const Glyph* last = nullptr;
        for (const auto& glyph : run.glyphs) if (glyph.end > begin && glyph.begin < end) {
            if (!first) first = &glyph;
            last = &glyph;
        }
        // One quad per selected run also avoids fractional-pixel seams.
        if (first) {
            selected.addPolygon(run.fromUnit.map(QPolygonF(QRectF(first->x0, 0, last->x1 - first->x0, 1))));
            selected.closeSubpath();
        }
    }
    return selected;
}
} // namespace hyprcapture::ui
