/////////////////////////////////////////////////////////////////////////////
// Name:        bridgewriter.cpp
// Author:      Verovio Team
// Created:     2026
// Copyright (c) Authors and others. All rights reserved.
/////////////////////////////////////////////////////////////////////////////

#include "bridgewriter.h"

//----------------------------------------------------------------------------

#include <algorithm>
#include <cassert>
#include <cmath>
#include <iomanip>
#include <iterator>
#include <locale>
#include <sstream>
#include <tuple>

//----------------------------------------------------------------------------

#include "bridgemusic.h"
#include "bridgepitchpos.h"
#include "csscolor.h"
#include "midifunctor.h"
#include "rend.h"
#include "runningelement.h"
#include "text.h"
#include "vrv.h"

//----------------------------------------------------------------------------

namespace vrv {

//----------------------------------------------------------------------------
// Local helpers - number/string formatting (docs/formato/especificacao-v1.md §7)
//----------------------------------------------------------------------------

namespace {

    // At most 6 significant digits, fixed notation (never scientific), "." decimal separator,
    // no trailing zeros, integers without ".0", "-0" normalized to "0". Locale-independent: the
    // stream is explicitly imbued with the classic ("C") locale, so LC_NUMERIC (a comma decimal
    // separator, e.g. tr_TR.UTF-8) never leaks in - this is what S05 acceptance criterion 4
    // (byte-identical export under a comma-locale) actually tests.
    std::string FormatNumber(double value)
    {
        if (!std::isfinite(value)) value = 0.0;
        if (value == 0.0) return "0"; // also normalizes -0.0

        const bool negative = (value < 0.0);
        const double absValue = std::fabs(value);

        // Number of fractional decimals that keeps 6 significant digits in total.
        int exponent = static_cast<int>(std::floor(std::log10(absValue)));
        int decimals = 5 - exponent;
        if (decimals < 0) decimals = 0;
        if (decimals > 12) decimals = 12;

        const double factor = std::pow(10.0, decimals);
        const double rounded = std::round(absValue * factor) / factor;
        if (rounded == 0.0) return "0";

        std::ostringstream oss;
        oss.imbue(std::locale::classic());
        oss << std::fixed << std::setprecision(decimals) << rounded;
        std::string s = oss.str();

        const std::size_t dot = s.find('.');
        if (dot != std::string::npos) {
            std::size_t last = s.find_last_not_of('0');
            if (s[last] == '.') --last;
            s.erase(last + 1);
        }

        return negative ? ("-" + s) : s;
    }

    std::string FormatColor(int color) { return StringFormat("#%06x", color & 0xFFFFFF); }

    // Class names, ids and glyph ids are always plain ASCII, but common text runs (D01) and glyph
    // font names can carry arbitrary UTF-8/control characters (e.g. an embedded newline in a
    // MusicXML credit line), so every control character is escaped, not just '"'/'\\'.
    std::string EscapeJsonString(const std::string &s)
    {
        static const char *const kHex = "0123456789abcdef";

        std::string out;
        out.reserve(s.size());
        for (unsigned char c : s) {
            switch (c) {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        out += "\\u00";
                        out.push_back(kHex[(c >> 4) & 0xF]);
                        out.push_back(kHex[c & 0xF]);
                    }
                    else {
                        out.push_back(static_cast<char>(c));
                    }
            }
        }
        return out;
    }

    void AppendNodeText(const pugi::xml_node &node, std::string &out)
    {
        for (pugi::xml_node child = node.first_child(); child; child = child.next_sibling()) {
            if (child.type() == pugi::node_pcdata || child.type() == pugi::node_cdata) {
                out += child.value();
            }
            else if (child.type() == pugi::node_element) {
                AppendNodeText(child, out);
            }
        }
    }

    // Runs of whitespace collapsed to one space, trimmed.
    std::string NormalizeSpace(const std::string &raw)
    {
        std::string out;
        bool pendingSpace = false;
        for (unsigned char c : raw) {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
                pendingSpace = !out.empty();
            }
            else {
                if (pendingSpace) out += ' ';
                pendingSpace = false;
                out += static_cast<char>(c);
            }
        }
        return out;
    }

    // The roles of respStmt/persName that credit the music itself (the set PgHead::
    // GenerateFromMEIHeader prints in the page header, plus author and poet - MusicXML's
    // spelling of a lyricist); an "encoder" or "editor" is not an author of the piece.
    bool IsAuthorRole(const std::string &role)
    {
        static const char *const kRoles[] = { "composer", "lyricist", "arranger", "translator", "harmonizer",
            "author", "poet" };
        return std::any_of(std::begin(kRoles), std::end(kRoles), [&](const char *r) { return role == r; });
    }

    // All descendant text of an element (a composer may wrap its name in <persName>).
    std::string NodeText(const pugi::xml_node &node)
    {
        std::string raw;
        AppendNodeText(node, raw);
        return NormalizeSpace(raw);
    }

    // The title as drawn: the text of the first top-level rend of the page header that is not
    // pushed to a side and not a credited person. Verovio's generated header (`--header auto`)
    // builds one rend labelled "title" whose first line is the main title; an encoded header
    // (MusicXML <credit>, MEI <pgHead>) carries no label, and the title is by convention the
    // centered (or unaligned) text - a composer sits on the right, a lyricist or catalog number
    // on the left.
    std::string TitleFromHeader(const RunningElement *header)
    {
        if (!header) return "";

        for (const Object *child : header->GetChildren()) {
            if (!child->Is(REND)) continue;
            const Rend *rend = vrv_cast<const Rend *>(child);

            const std::string label = rend->GetLabel();
            if (!label.empty() && label != "title") continue;
            const data_HORIZONTALALIGNMENT halign = rend->GetHalign();
            if (halign == HORIZONTALALIGNMENT_left || halign == HORIZONTALALIGNMENT_right) continue;

            for (const Object *object : rend->FindAllDescendantsByType(TEXT)) {
                const std::string text = NormalizeSpace(UTF32to8(vrv_cast<const Text *>(object)->GetText()));
                if (!text.empty()) return text;
            }
        }
        return "";
    }

    std::string LineCapString(LineCapStyle cap)
    {
        switch (cap) {
            case LINECAP_BUTT: return "butt";
            case LINECAP_ROUND: return "round";
            case LINECAP_SQUARE: return "square";
            case LINECAP_DEFAULT:
            default: return "default";
        }
    }

    std::string LineJoinString(LineJoinStyle join)
    {
        switch (join) {
            case LINEJOIN_ARCS: return "arcs";
            case LINEJOIN_BEVEL: return "bevel";
            case LINEJOIN_MITER: return "miter";
            case LINEJOIN_MITER_CLIP: return "miter-clip";
            case LINEJOIN_ROUND: return "round";
            case LINEJOIN_DEFAULT:
            default: return "default";
        }
    }

    // `none`/`justify` normalize to `left` (§5.4).
    std::string AlignString(data_HORIZONTALALIGNMENT alignment)
    {
        switch (alignment) {
            case HORIZONTALALIGNMENT_center: return "center";
            case HORIZONTALALIGNMENT_right: return "right";
            default: return "left";
        }
    }

} // namespace

//----------------------------------------------------------------------------
// Local helpers - CSS class bold/italic resolution (§6, ported from lottiewriter.cpp)
//----------------------------------------------------------------------------

namespace {

    // Reproduces SvgDeviceContext::Commit's global CSS rule ("g.ending, g.fing, g.reh, g.tempo
    // {font-weight:bold;} g.dir, g.dynam, g.mNum {font-style:italic;} g.label
    // {font-weight:normal;}"), so common-text runs come out with the same effective bold/italic
    // as the SVG even though the format never carries CSS classes to the reader. Cumulative down
    // the tree, matching CSS inheritance: "label" always wins over an ancestor's bold.
    struct TextStyleContext {
        bool bold = false;
        bool italic = false;
    };

    bool HasClassToken(const std::string &classNames, const char *token)
    {
        std::istringstream iss(classNames);
        std::string word;
        while (iss >> word) {
            if (word == token) return true;
        }
        return false;
    }

    TextStyleContext ApplyClassStyleRule(const std::string &classNames, TextStyleContext ctx)
    {
        if (HasClassToken(classNames, "ending") || HasClassToken(classNames, "fing") || HasClassToken(classNames, "reh")
            || HasClassToken(classNames, "tempo")) {
            ctx.bold = true;
        }
        if (HasClassToken(classNames, "dir") || HasClassToken(classNames, "dynam") || HasClassToken(classNames, "mNum")) {
            ctx.italic = true;
        }
        if (HasClassToken(classNames, "label")) {
            ctx.bold = false;
        }
        return ctx;
    }

} // namespace

//----------------------------------------------------------------------------
// Local helpers - page metrics (§3, ported from lottiewriter.cpp ComputePageMetrics)
//----------------------------------------------------------------------------

namespace {

    struct PageMetrics {
        int wpx = 0;
        int hpx = 0;
        int vw = 0;
        int vh = 0;
        double scale = 1.0;
        double tx = 0.0;
        double ty = 0.0;
    };

    // Non-facsimile viewBox only: BridgeDeviceContext/BridgePage carry no facsimile flag yet
    // (SvgDeviceContext::SetFacsimile has no Bridge equivalent), and the test corpus has no
    // facsimile-encoded piece either - see docs/plano/S05-writer-json.md notes.
    PageMetrics ComputePageMetrics(const BridgePage &page)
    {
        PageMetrics metrics;

        if (page.baseWidth && page.baseHeight) {
            metrics.wpx = page.baseWidth;
            metrics.hpx = page.baseHeight;
        }
        else {
            metrics.wpx = static_cast<int>(std::ceil(page.width * page.userScaleX));
            metrics.hpx = static_cast<int>(std::ceil(page.height * page.userScaleY));
        }

        metrics.vw = static_cast<int>(page.width * page.viewBoxFactor);
        metrics.vh = static_cast<int>(page.contentHeight * page.viewBoxFactor);

        const double scaleX = (metrics.vw != 0) ? static_cast<double>(metrics.wpx) / metrics.vw : 1.0;
        const double scaleY = (metrics.vh != 0) ? static_cast<double>(metrics.hpx) / metrics.vh : 1.0;
        metrics.scale = std::min(scaleX, scaleY);

        metrics.tx = (metrics.wpx - metrics.vw * metrics.scale) / 2.0;
        metrics.ty = (metrics.hpx - metrics.vh * metrics.scale) / 2.0;

        return metrics;
    }

} // namespace

//----------------------------------------------------------------------------
// Local helpers - geometry
//----------------------------------------------------------------------------

namespace {

    void AppendFlatVec(std::string &out, const std::vector<BridgeVec> &vecs)
    {
        out += '[';
        for (std::size_t i = 0; i < vecs.size(); ++i) {
            if (i) out += ',';
            out += FormatNumber(vecs[i].x);
            out += ',';
            out += FormatNumber(vecs[i].y);
        }
        out += ']';
    }

    void AppendBezier(std::string &out, const BridgeBezier &bezier)
    {
        out += "{\"closed\":";
        out += bezier.closed ? "true" : "false";
        out += ",\"v\":";
        AppendFlatVec(out, bezier.v);
        out += ",\"i\":";
        AppendFlatVec(out, bezier.i);
        out += ",\"o\":";
        AppendFlatVec(out, bezier.o);
        out += '}';
    }

    void AppendBezierArray(std::string &out, const std::vector<BridgeBezier> &paths)
    {
        out += '[';
        for (std::size_t i = 0; i < paths.size(); ++i) {
            if (i) out += ',';
            AppendBezier(out, paths[i]);
        }
        out += ']';
    }

    // Common style block shared by path/rect/ellipse shapes (§5.2). fillOpacity/strokeOpacity are
    // omitted when 1.0; dash is omitted when there is no dashing; every other field is always
    // written (no "ausente quando" clause for them in the spec).
    void AppendShapeStyle(std::string &out, const BridgeShape &shape)
    {
        if (!shape.hasFill) {
            out += ",\"fill\":\"none\"";
        }
        else if (shape.fillColor != COLOR_NONE) {
            out += ",\"fill\":\"" + FormatColor(shape.fillColor) + "\"";
        }
        if (shape.fillOpacity != 1.0) {
            out += ",\"fillOpacity\":" + FormatNumber(shape.fillOpacity);
        }

        if (!shape.hasStroke) {
            out += ",\"stroke\":\"none\"";
        }
        else if (shape.strokeColor != COLOR_NONE) {
            out += ",\"stroke\":\"" + FormatColor(shape.strokeColor) + "\"";
        }
        out += ",\"strokeWidth\":" + FormatNumber(shape.strokeWidth);
        if (shape.strokeOpacity != 1.0) {
            out += ",\"strokeOpacity\":" + FormatNumber(shape.strokeOpacity);
        }

        out += ",\"lineCap\":\"" + LineCapString(shape.lineCap) + "\"";
        out += ",\"lineJoin\":\"" + LineJoinString(shape.lineJoin) + "\"";

        if (shape.dashLength > 0) {
            out += ",\"dash\":[" + FormatNumber(shape.dashLength) + "," + FormatNumber(shape.gapLength) + "]";
        }
    }

    void AppendShape(std::string &out, const BridgeShape &shape)
    {
        switch (shape.kind) {
            case BridgeShapeKind::Rect: {
                const double x = shape.center.x - shape.size.x / 2.0;
                const double y = shape.center.y - shape.size.y / 2.0;
                out += "{\"t\":\"r\",\"x\":" + FormatNumber(x) + ",\"y\":" + FormatNumber(y)
                    + ",\"w\":" + FormatNumber(shape.size.x) + ",\"h\":" + FormatNumber(shape.size.y)
                    + ",\"rx\":" + FormatNumber(shape.radius);
                AppendShapeStyle(out, shape);
                out += '}';
                break;
            }
            case BridgeShapeKind::Ellipse: {
                out += "{\"t\":\"e\",\"cx\":" + FormatNumber(shape.center.x) + ",\"cy\":" + FormatNumber(shape.center.y)
                    + ",\"rx\":" + FormatNumber(shape.size.x / 2.0) + ",\"ry\":" + FormatNumber(shape.size.y / 2.0);
                AppendShapeStyle(out, shape);
                out += '}';
                break;
            }
            case BridgeShapeKind::Path:
            default: {
                out += "{\"t\":\"p\",\"paths\":";
                AppendBezierArray(out, shape.paths);
                AppendShapeStyle(out, shape);
                out += '}';
                break;
            }
        }
    }

    void AppendGlyphUse(std::string &out, const BridgeGlyphUse &use)
    {
        out += "{\"t\":\"u\",\"g\":\"" + EscapeJsonString(use.glyphId) + "\",\"x\":" + FormatNumber(use.x)
            + ",\"y\":" + FormatNumber(use.y) + ",\"sx\":" + FormatNumber(use.sx) + ",\"sy\":" + FormatNumber(use.sy)
            + '}';
    }

    void AppendTextRun(std::string &out, const BridgeTextRun &run, const TextStyleContext &ctx)
    {
        const bool bold = (run.weight == FONTWEIGHT_bold) || ctx.bold;
        const bool italic
            = (run.style == FONTSTYLE_italic) || (run.style == FONTSTYLE_oblique) || ctx.italic;

        out += "{\"t\":\"t\",\"s\":\"" + EscapeJsonString(UTF32to8(run.text)) + "\"";
        out += ",\"x\":" + FormatNumber(run.origin.x) + ",\"y\":" + FormatNumber(run.origin.y);
        out += ",\"size\":" + FormatNumber(run.pointSize);
        out += ",\"align\":\"" + AlignString(run.alignment) + "\"";
        out += ",\"letterSpacing\":" + FormatNumber(run.letterSpacing);
        out += ",\"bold\":";
        out += bold ? "true" : "false";
        out += ",\"italic\":";
        out += italic ? "true" : "false";
        out += ",\"family\":\"" + EscapeJsonString(run.family) + "\"";
        if (run.color != COLOR_NONE) {
            out += ",\"color\":\"" + FormatColor(run.color) + "\"";
        }
        out += '}';
    }

    void AppendChild(std::string &out, const BridgeChild &child, const TextStyleContext &ctx);

    void AppendNode(std::string &out, const BridgeNode &node, TextStyleContext ctx)
    {
        ctx = ApplyClassStyleRule(node.className, ctx);

        out += "{\"t\":\"g\"";
        if (!node.id.empty()) {
            out += ",\"id\":\"" + EscapeJsonString(node.id) + "\"";
        }
        out += ",\"class\":\"" + EscapeJsonString(node.className) + "\"";
        if (!node.colorCss.empty()) {
            out += ",\"color\":\"" + FormatColor(ResolveColor(node.colorCss, COLOR_BLACK)) + "\"";
        }
        out += ",\"hidden\":";
        out += node.hidden ? "true" : "false";
        if (node.hasRotation) {
            out += ",\"rotate\":{\"angle\":" + FormatNumber(node.rotation) + ",\"origin\":["
                + FormatNumber(node.rotationOrigin.x) + "," + FormatNumber(node.rotationOrigin.y) + "]}";
        }
        if (node.hasBBox) {
            out += ",\"bbox\":[" + FormatNumber(node.bbox[0]) + "," + FormatNumber(node.bbox[1]) + ","
                + FormatNumber(node.bbox[2]) + "," + FormatNumber(node.bbox[3]) + "]";
        }
        if (node.hasLines) {
            out += ",\"lines\":[" + FormatNumber(node.lines[0]) + "," + FormatNumber(node.lines[1]) + ","
                + FormatNumber(node.lines[2]) + "]";
        }
        if (node.hasLedger) {
            out += ",\"ledger\":[" + FormatNumber(node.ledger[0]) + "," + FormatNumber(node.ledger[1]) + "]";
        }
        if (node.hasLedgerCue) {
            out += ",\"ledgerCue\":[" + FormatNumber(node.ledgerCue[0]) + "," + FormatNumber(node.ledgerCue[1])
                + "]";
        }
        if (node.hasGlyphScale) {
            out += ",\"gs\":[" + FormatNumber(node.glyphScale[0]) + "," + FormatNumber(node.glyphScale[1]) + "]";
        }
        if (node.hasInner) {
            out += ",\"inner\":[" + FormatNumber(node.inner[0]) + "," + FormatNumber(node.inner[1]) + "]";
        }
        if (!node.staffRef.empty()) {
            out += ",\"staff\":\"" + EscapeJsonString(node.staffRef) + "\"";
        }
        out += ",\"children\":[";
        for (std::size_t i = 0; i < node.children.size(); ++i) {
            if (i) out += ',';
            AppendChild(out, node.children[i], ctx);
        }
        out += "]}";
    }

    void AppendChild(std::string &out, const BridgeChild &child, const TextStyleContext &ctx)
    {
        if (child.group) {
            AppendNode(out, *child.group, ctx);
        }
        else if (child.text) {
            AppendTextRun(out, *child.text, ctx);
        }
        else if (child.glyphUse) {
            AppendGlyphUse(out, *child.glyphUse);
        }
        else {
            AppendShape(out, child.shape);
        }
    }

    void AppendPage(std::string &out, const BridgePage &page, int index)
    {
        const PageMetrics metrics = ComputePageMetrics(page);

        out += "{\"index\":" + std::to_string(index);
        out += ",\"width\":" + std::to_string(page.width);
        out += ",\"height\":" + std::to_string(page.height);
        out += ",\"contentHeight\":" + std::to_string(page.contentHeight);
        out += ",\"viewBoxFactor\":" + FormatNumber(page.viewBoxFactor);
        out += ",\"viewBox\":[0,0," + std::to_string(metrics.vw) + "," + std::to_string(metrics.vh) + "]";
        out += ",\"baseWidth\":" + std::to_string(page.baseWidth);
        out += ",\"baseHeight\":" + std::to_string(page.baseHeight);
        out += ",\"userScaleX\":" + FormatNumber(page.userScaleX);
        out += ",\"userScaleY\":" + FormatNumber(page.userScaleY);
        out += ",\"widthPx\":" + std::to_string(metrics.wpx);
        out += ",\"heightPx\":" + std::to_string(metrics.hpx);
        out += ",\"fit\":{\"scale\":" + FormatNumber(metrics.scale) + ",\"tx\":" + FormatNumber(metrics.tx)
            + ",\"ty\":" + FormatNumber(metrics.ty) + "}";
        out += ",\"origin\":[" + std::to_string(page.originX) + "," + std::to_string(page.originY) + "]";
        out += ",\"root\":";
        if (page.root) {
            AppendNode(out, *page.root, TextStyleContext{});
        }
        else {
            out += "null";
        }
        out += "}";
    }

    void AppendGlyphDef(std::string &out, const BridgeGlyphDef &def)
    {
        out += "{\"font\":\"" + EscapeJsonString(def.font) + "\",\"codepoint\":\"" + EscapeJsonString(def.codepoint)
            + "\",\"unitsPerEm\":" + std::to_string(def.unitsPerEm) + ",\"horizAdvX\":" + std::to_string(def.horizAdvX)
            + ",\"bbox\":[" + FormatNumber(def.bbox[0]) + "," + FormatNumber(def.bbox[1]) + ","
            + FormatNumber(def.bbox[2]) + "," + FormatNumber(def.bbox[3]) + "],\"paths\":";
        AppendBezierArray(out, def.paths);
        out += '}';
    }

} // namespace

//----------------------------------------------------------------------------
// BridgeWriter
//----------------------------------------------------------------------------

std::string BridgeWriter::WriteScene(const std::vector<const BridgePage *> &pages)
{
    std::string out;
    out.reserve(1 << 20);
    out += "{\"pages\":[";
    for (std::size_t i = 0; i < pages.size(); ++i) {
        if (i) out += ',';
        assert(pages[i]);
        AppendPage(out, *pages[i], static_cast<int>(i));
    }
    out += "]}";
    return out;
}

std::string BridgeWriter::WriteGlyphs(const std::map<std::string, BridgeGlyphDef> &glyphs)
{
    std::string out;
    out.reserve(1 << 16);
    out += '{';
    bool first = true;
    // std::map<std::string, ...> already iterates in ascending key order, satisfying the "glyph
    // dictionaries are ordered by glyphId" determinism rule for free.
    for (const auto &entry : glyphs) {
        if (!first) out += ',';
        first = false;
        out += '"';
        out += EscapeJsonString(entry.first);
        out += "\":";
        AppendGlyphDef(out, entry.second);
    }
    out += '}';
    return out;
}

BridgeMeta BridgeWriter::ExtractMeta(const pugi::xml_document &header, const RunningElement *renderedHeader)
{
    BridgeMeta meta;
    meta.title = TitleFromHeader(renderedHeader);

    // A union of absolute paths yields the nodes in document order.
    const pugi::xpath_node_set people = header.select_nodes(
        "//fileDesc/titleStmt/composer | //fileDesc/titleStmt/lyricist | //fileDesc/titleStmt/arranger"
        " | //fileDesc/titleStmt/author | //fileDesc/titleStmt/respStmt/persName");
    for (const pugi::xpath_node &entry : people) {
        const pugi::xml_node person = entry.node();
        BridgeCreator creator;
        creator.name = NodeText(person);
        if (creator.name.empty()) continue;
        const std::string element = person.name();
        creator.role = (element == "persName") ? person.attribute("role").as_string() : element;
        if (element == "persName" && !IsAuthorRole(creator.role)) continue;

        const bool duplicate = std::any_of(meta.creators.begin(), meta.creators.end(),
            [&](const BridgeCreator &other) { return other.name == creator.name && other.role == creator.role; });
        if (!duplicate) meta.creators.push_back(std::move(creator));
    }

    return meta;
}

std::string BridgeWriter::WriteMeta(const BridgeMeta &meta)
{
    std::string out = "{";
    bool first = true;
    if (!meta.title.empty()) {
        out += "\"title\":\"" + EscapeJsonString(meta.title) + "\"";
        first = false;
    }
    if (!meta.creators.empty()) {
        if (!first) out += ',';
        out += "\"creators\":[";
        for (std::size_t i = 0; i < meta.creators.size(); ++i) {
            if (i) out += ',';
            out += "{\"name\":\"" + EscapeJsonString(meta.creators[i].name) + "\"";
            if (!meta.creators[i].role.empty()) {
                out += ",\"role\":\"" + EscapeJsonString(meta.creators[i].role) + "\"";
            }
            out += '}';
        }
        out += ']';
    }
    out += '}';
    return out;
}

std::string BridgeWriter::WriteManifest(const std::string &generator, int pageCount, bool hasTimemap, bool hasMeta,
    bool hasAlternates, bool hasDebug, bool hasMidi, bool hasPitchPos, bool hasMusic)
{
    std::string out = "{\"format\":\"vsb\",\"version\":1,\"generator\":\"" + EscapeJsonString(generator) + "\"";
    // §2.1: pageCount is scene.pages only - alternates.json's pages are never counted here, even
    // when they exist.
    out += ",\"pageCount\":" + std::to_string(pageCount);
    out += ",\"files\":{\"scene\":\"scene.json\",\"glyphs\":\"glyphs.json\"";
    if (hasTimemap) {
        out += ",\"timemap\":\"timemap.json\"";
    }
    if (hasMeta) {
        out += ",\"meta\":\"meta.json\"";
    }
    if (hasAlternates) {
        out += ",\"alternates\":\"alternates.json\"";
    }
    if (hasMidi) {
        out += ",\"midi\":\"midi.json\"";
    }
    if (hasPitchPos) {
        out += ",\"pitchpos\":\"pitchpos.json\"";
    }
    if (hasMusic) {
        out += ",\"music\":\"music.json\"";
    }
    if (hasDebug) {
        out += ",\"debugOptions\":\"debug-options.json\",\"debugSource\":\"debug-source.txt\"";
    }
    out += "}}";
    return out;
}

std::string BridgeWriter::WriteAlternates(const std::vector<BridgeAlternateSequence> &sequences)
{
    std::string out;
    out += "{\"sequences\":[";
    for (std::size_t s = 0; s < sequences.size(); ++s) {
        if (s) out += ',';
        const BridgeAlternateSequence &sequence = sequences[s];
        out += "{\"start\":\"" + EscapeJsonString(sequence.start) + "\",\"pages\":[";
        for (std::size_t p = 0; p < sequence.pages.size(); ++p) {
            if (p) out += ',';
            assert(sequence.pages[p]);
            AppendPage(out, *sequence.pages[p], static_cast<int>(p));
        }
        out += "]}";
    }
    out += "]}";
    return out;
}

namespace {

    // G01 (docs/plano/G01-gravador-de-notas-midi.md §"Dois relógios"): converts a quarter-note
    // time (GenerateMIDIFunctor's own unit, before "* tpq") into milliseconds, following the exact
    // tempo breakpoints recorded in MIDIEventLog::tempos - the same piecewise integration a MIDI
    // player performs over the .mid's tempo track, without the .mid's own tick quantization.
    // Doc::ExportMIDI always seeds a breakpoint at quarter time 0 (the initial tempo, even with no
    // explicit <tempo>/@midi.bpm), so `tempos` is never empty when `eventLog` was ever used.
    class TempoMap {
    public:
        explicit TempoMap(const std::vector<std::pair<double, double>> &tempos)
        {
            std::vector<std::pair<double, double>> sorted = tempos;
            if (sorted.empty()) sorted.push_back({ 0.0, MIDI_TEMPO });
            std::stable_sort(sorted.begin(), sorted.end(),
                [](const std::pair<double, double> &a, const std::pair<double, double> &b) {
                    return a.first < b.first;
                });

            double ms = 0.0;
            for (std::size_t i = 0; i < sorted.size(); ++i) {
                if (i > 0) {
                    ms += (sorted[i].first - sorted[i - 1].first) * 60000.0 / sorted[i - 1].second;
                }
                m_breakpoints.push_back({ sorted[i].first, ms, sorted[i].second });
            }
        }

        double ToMs(double quarterTime) const
        {
            std::size_t index = 0;
            for (std::size_t i = 0; i < m_breakpoints.size(); ++i) {
                if (std::get<0>(m_breakpoints[i]) > quarterTime) break;
                index = i;
            }
            const auto &breakpoint = m_breakpoints[index];
            return std::get<1>(breakpoint) + (quarterTime - std::get<0>(breakpoint)) * 60000.0 / std::get<2>(breakpoint);
        }

    private:
        // (quarterTime, msAtQuarterTime, bpmFromHere)
        std::vector<std::tuple<double, double, double>> m_breakpoints;
    };

} // namespace

namespace {

    const char *const PITCHPOS_LETTERS = "cdefgab";

    void AppendAlterations(std::string &out, const std::map<std::string, int> &alterations)
    {
        out += '{';
        bool first = true;
        for (const auto &[name, alteration] : alterations) {
            if (!first) out += ',';
            first = false;
            out += "\"" + name + "\":" + std::to_string(alteration);
        }
        out += '}';
    }

} // namespace

std::string BridgeWriter::WritePitchPos(const BridgePitchPos &pitchPos)
{
    std::string out = "{\"events\":{";
    bool first = true;
    for (const auto &[id, event] : pitchPos.events) {
        if (!first) out += ',';
        first = false;
        out += "\"" + EscapeJsonString(id) + "\":{\"t\":\"";
        out += event.isNote ? 'n' : 'r';
        out += "\",\"co\":" + std::to_string(event.clefLocOffset);
        if (event.shift != 0) out += ",\"sh\":" + std::to_string(event.shift);
        if (!event.key.empty()) {
            // Letters in c..b order (std::map<int, int> already iterates by pname)
            out += ",\"key\":{";
            bool firstKey = true;
            for (const auto &[pname, alteration] : event.key) {
                if (!firstKey) out += ',';
                firstKey = false;
                out += std::string("\"") + PITCHPOS_LETTERS[pname - 1] + "\":" + std::to_string(alteration);
            }
            out += '}';
        }
        if (!pitchPos.layout) {
            // No layout (no caller since M05-P): the column accidentals are unknown (§2.8), not "none in force"
            out += ",\"acc\":null";
        }
        else if (!event.acc.empty()) {
            out += ",\"acc\":";
            AppendAlterations(out, event.acc);
        }
        if (event.isNote) {
            out += std::string(",\"pn\":\"") + PITCHPOS_LETTERS[event.pname - 1] + "\"";
            out += ",\"o\":" + std::to_string(event.oct);
            out += ",\"alt\":" + std::to_string(event.alt);
            out += pitchPos.layout ? ",\"loc\":" + std::to_string(event.loc) : std::string(",\"loc\":null");
        }
        if (event.dur > 0) {
            out += ",\"dur\":" + std::to_string(event.dur);
            if (event.dots > 0) out += ",\"dots\":" + std::to_string(event.dots);
        }
        out += '}';
    }
    out += "}}";
    return out;
}

std::string BridgeWriter::WriteMidi(const MIDIEventLog &log)
{
    const TempoMap tempoMap(log.tempos);

    std::vector<const MIDIEventRecord *> notes;
    std::vector<const MIDIEventRecord *> pedal;
    for (const MIDIEventRecord &event : log.events) {
        if (event.type == MIDIEventRecord::Type::Note) {
            notes.push_back(&event);
        }
        else {
            pedal.push_back(&event);
        }
    }
    // §2.7: notes ordered by onset (then staff/layer/pitch, for a stable/deterministic order across
    // otherwise-simultaneous notes - same tie-break spirit as the timemap's own entries); pedal by
    // time. std::stable_sort keeps each staff/layer's own emission order among exact ties.
    std::stable_sort(notes.begin(), notes.end(), [](const MIDIEventRecord *a, const MIDIEventRecord *b) {
        return std::tie(a->onQ, a->staff, a->layer, a->pitch) < std::tie(b->onQ, b->staff, b->layer, b->pitch);
    });
    std::stable_sort(pedal.begin(), pedal.end(),
        [](const MIDIEventRecord *a, const MIDIEventRecord *b) { return a->onQ < b->onQ; });

    std::string out;
    out += "{\"notes\":[";
    for (std::size_t i = 0; i < notes.size(); ++i) {
        if (i) out += ',';
        const MIDIEventRecord &note = *notes[i];
        out += "{\"id\":\"" + EscapeJsonString(note.id) + "\"";
        out += ",\"on\":" + FormatNumber(tempoMap.ToMs(note.onQ));
        out += ",\"off\":" + FormatNumber(tempoMap.ToMs(note.offQ));
        out += ",\"p\":" + std::to_string(note.pitch);
        out += ",\"s\":" + std::to_string(note.staff);
        out += ",\"l\":" + std::to_string(note.layer);
        if (note.channel) out += ",\"c\":" + std::to_string(note.channel);
        if (note.program) out += ",\"pg\":" + std::to_string(note.program);
        out += ",\"v\":" + std::to_string(note.velocity);
        if (!note.tied.empty()) {
            out += ",\"tied\":[";
            for (std::size_t t = 0; t < note.tied.size(); ++t) {
                if (t) out += ',';
                out += "\"" + EscapeJsonString(note.tied[t]) + "\"";
            }
            out += ']';
        }
        if (note.ornament) out += ",\"orn\":true";
        out += '}';
    }
    out += "],\"pedal\":[";
    for (std::size_t i = 0; i < pedal.size(); ++i) {
        if (i) out += ',';
        const MIDIEventRecord &event = *pedal[i];
        out += "{\"id\":\"" + EscapeJsonString(event.id) + "\"";
        out += ",\"t\":" + FormatNumber(tempoMap.ToMs(event.onQ));
        out += ",\"dir\":\"";
        out += (event.type == MIDIEventRecord::Type::PedalDown) ? "down" : "up";
        out += "\",\"s\":" + std::to_string(event.staff);
        if (event.channel) out += ",\"c\":" + std::to_string(event.channel);
        out += '}';
    }
    out += "]}";
    return out;
}

namespace {

    // A nullable string: null for "", else the escaped text in quotes
    std::string NullableString(const std::string &s)
    {
        return s.empty() ? std::string("null") : "\"" + EscapeJsonString(s) + "\"";
    }

    void AppendEvent(std::string &out, const BridgeMusicEvent &event)
    {
        out += "{\"id\":\"" + EscapeJsonString(event.id) + "\"";
        out += ",\"t\":\"" + event.t + "\"";
        out += ",\"chord\":" + NullableString(event.chord);
        out += ",\"grace\":" + (event.grace.empty() ? std::string("false") : NullableString(event.grace));
        if (event.tuplet.num > 0) {
            out += ",\"tuplet\":{\"num\":" + std::to_string(event.tuplet.num);
            out += ",\"numbase\":" + std::to_string(event.tuplet.numbase) + "}";
        }
        else {
            out += ",\"tuplet\":null";
        }
        out += '}';
    }

    void AppendMeasure(std::string &out, const BridgeMusicMeasure &measure)
    {
        out += "{\"id\":\"" + EscapeJsonString(measure.id) + "\"";
        out += ",\"index\":" + std::to_string(measure.index);
        out += ",\"n\":\"" + EscapeJsonString(measure.n) + "\"";
        out += ",\"left\":" + NullableString(measure.left);
        out += ",\"right\":" + NullableString(measure.right);
        out += ",\"ending\":";
        out += measure.ending.empty() ? std::string("null") : "{\"n\":\"" + EscapeJsonString(measure.ending) + "\"}";
        out += ",\"meter\":{\"count\":" + std::to_string(measure.meter.count);
        out += ",\"unit\":" + std::to_string(measure.meter.unit);
        out += ",\"sym\":" + NullableString(measure.meter.sym) + "}";
        out += ",\"key\":{\"sig\":" + NullableString(measure.key.sig);
        out += ",\"fifths\":" + std::to_string(measure.key.fifths);
        out += ",\"mode\":" + NullableString(measure.key.mode) + "}";
        out += ",\"staves\":[";
        for (std::size_t s = 0; s < measure.staves.size(); ++s) {
            if (s) out += ',';
            const BridgeMusicStaff &staff = measure.staves[s];
            out += "{\"n\":" + std::to_string(staff.n) + ",\"layers\":[";
            for (std::size_t l = 0; l < staff.layers.size(); ++l) {
                if (l) out += ',';
                const BridgeMusicLayer &layer = staff.layers[l];
                out += "{\"n\":" + std::to_string(layer.n) + ",\"events\":[";
                for (std::size_t e = 0; e < layer.events.size(); ++e) {
                    if (e) out += ',';
                    AppendEvent(out, layer.events[e]);
                }
                out += "]}";
            }
            out += "]}";
        }
        out += "]}";
    }

    void AppendHarmony(std::string &out, const BridgeMusicHarmony &harmony)
    {
        out += "{\"id\":\"" + EscapeJsonString(harmony.id) + "\"";
        out += ",\"measure\":" + std::to_string(harmony.measure);
        out += ",\"staff\":" + std::to_string(harmony.staff);
        out += ",\"tstamp\":" + FormatNumber(harmony.tstamp);
        out += ",\"root\":" + NullableString(harmony.root);
        out += ",\"rootAlter\":" + (harmony.root.empty() ? std::string("null") : std::to_string(harmony.rootAlter));
        out += ",\"kind\":" + NullableString(harmony.kind);
        out += ",\"kindText\":" + NullableString(harmony.kindText);
        out += ",\"bass\":" + NullableString(harmony.bass);
        out += ",\"bassAlter\":" + (harmony.bass.empty() ? std::string("null") : std::to_string(harmony.bassAlter));
        out += ",\"degrees\":[";
        for (std::size_t d = 0; d < harmony.degrees.size(); ++d) {
            if (d) out += ',';
            const BridgeMusicDegree &degree = harmony.degrees[d];
            out += "{\"value\":" + std::to_string(degree.value) + ",\"alter\":" + std::to_string(degree.alter);
            out += ",\"type\":\"" + EscapeJsonString(degree.type) + "\"}";
        }
        out += "],\"numeral\":";
        if (harmony.numeralRoot.empty()) {
            out += "null";
        }
        else {
            out += "{\"root\":\"" + EscapeJsonString(harmony.numeralRoot) + "\"";
            out += ",\"alter\":" + std::to_string(harmony.numeralAlter) + "}";
        }
        out += ",\"text\":\"" + EscapeJsonString(harmony.text) + "\"}";
    }

    void AppendDirection(std::string &out, const BridgeMusicDirection &direction)
    {
        out += "{\"id\":\"" + EscapeJsonString(direction.id) + "\"";
        out += ",\"measure\":" + std::to_string(direction.measure);
        out += ",\"staff\":" + std::to_string(direction.staff);
        out += ",\"tstamp\":" + FormatNumber(direction.tstamp);
        out += ",\"place\":" + NullableString(direction.place);
        out += ",\"text\":\"" + EscapeJsonString(direction.text) + "\"}";
    }

} // namespace

std::string BridgeWriter::WriteMusic(const BridgeMusic &music)
{
    std::string out = "{\"version\":1,\"parts\":[";
    for (std::size_t p = 0; p < music.parts.size(); ++p) {
        if (p) out += ',';
        const BridgeMusicPart &part = music.parts[p];
        out += "{\"id\":\"" + EscapeJsonString(part.id) + "\",\"name\":" + NullableString(part.name);
        out += ",\"staves\":[";
        for (std::size_t s = 0; s < part.staves.size(); ++s) {
            if (s) out += ',';
            out += std::to_string(part.staves[s]);
        }
        out += "]}";
    }
    out += "],\"measures\":[";
    for (std::size_t m = 0; m < music.measures.size(); ++m) {
        if (m) out += ',';
        AppendMeasure(out, music.measures[m]);
    }
    out += "],\"ornaments\":[";
    for (std::size_t o = 0; o < music.ornaments.size(); ++o) {
        if (o) out += ',';
        const BridgeMusicOrnament &ornament = music.ornaments[o];
        out += "{\"id\":\"" + EscapeJsonString(ornament.id) + "\"";
        out += ",\"kind\":\"" + ornament.kind + "\"";
        out += ",\"measure\":" + std::to_string(ornament.measure);
        out += ",\"startid\":" + NullableString(ornament.startid);
        out += ",\"tstamp\":" + (ornament.tstamp == 0.0 ? std::string("null") : FormatNumber(ornament.tstamp));
        out += ",\"form\":" + NullableString(ornament.form);
        out += std::string(",\"delayed\":") + (ornament.delayed ? "true" : "false");
        out += ",\"accidUpper\":" + (ornament.accidUpper ? std::to_string(*ornament.accidUpper) : std::string("null"));
        out += ",\"accidLower\":" + (ornament.accidLower ? std::to_string(*ornament.accidLower) : std::string("null"));
        out += "}";
    }
    out += "],\"harmonies\":[";
    for (std::size_t h = 0; h < music.harmonies.size(); ++h) {
        if (h) out += ',';
        AppendHarmony(out, music.harmonies[h]);
    }
    out += "],\"directions\":[";
    for (std::size_t d = 0; d < music.directions.size(); ++d) {
        if (d) out += ',';
        AppendDirection(out, music.directions[d]);
    }
    out += "],\"tempi\":[";
    for (std::size_t t = 0; t < music.tempi.size(); ++t) {
        if (t) out += ',';
        const BridgeMusicTempo &tempo = music.tempi[t];
        out += "{\"id\":\"" + EscapeJsonString(tempo.id) + "\"";
        out += ",\"measure\":" + std::to_string(tempo.measure);
        out += ",\"bpm\":" + (tempo.bpm > 0.0 ? FormatNumber(tempo.bpm) : std::string("null"));
        out += ",\"text\":" + NullableString(tempo.text) + "}";
    }
    out += "],\"dynamics\":[";
    for (std::size_t d = 0; d < music.dynamics.size(); ++d) {
        if (d) out += ',';
        const BridgeMusicDynamic &dynamic = music.dynamics[d];
        out += "{\"id\":\"" + EscapeJsonString(dynamic.id) + "\"";
        out += ",\"measure\":" + std::to_string(dynamic.measure);
        out += ",\"staff\":" + std::to_string(dynamic.staff);
        out += ",\"startid\":" + NullableString(dynamic.startid);
        out += ",\"level\":\"" + EscapeJsonString(dynamic.level) + "\"}";
    }
    out += "],\"hairpins\":[";
    for (std::size_t h = 0; h < music.hairpins.size(); ++h) {
        if (h) out += ',';
        const BridgeMusicHairpin &hairpin = music.hairpins[h];
        out += "{\"id\":\"" + EscapeJsonString(hairpin.id) + "\"";
        out += ",\"staff\":" + std::to_string(hairpin.staff);
        out += ",\"form\":\"" + hairpin.form + "\"";
        out += ",\"startid\":\"" + EscapeJsonString(hairpin.startid) + "\"";
        out += ",\"endid\":\"" + EscapeJsonString(hairpin.endid) + "\"}";
    }
    out += "],\"slurs\":[";
    for (std::size_t s = 0; s < music.slurs.size(); ++s) {
        if (s) out += ',';
        const BridgeMusicSlur &slur = music.slurs[s];
        out += "{\"id\":\"" + EscapeJsonString(slur.id) + "\"";
        out += ",\"startid\":\"" + EscapeJsonString(slur.startid) + "\"";
        out += ",\"endid\":\"" + EscapeJsonString(slur.endid) + "\"}";
    }
    out += ']';
    const auto appendIds = [&out](const char *name, const std::vector<std::string> &ids) {
        out += std::string(",\"") + name + "\":[";
        for (std::size_t i = 0; i < ids.size(); ++i) {
            if (i) out += ',';
            out += '"' + EscapeJsonString(ids[i]) + '"';
        }
        out += ']';
    };
    appendIds("staccato", music.staccato);
    appendIds("accents", music.accents);
    appendIds("arpeggios", music.arpeggios);
    out += ",\"fingerings\":[";
    for (std::size_t f = 0; f < music.fingerings.size(); ++f) {
        if (f) out += ',';
        const BridgeMusicFingering &fingering = music.fingerings[f];
        out += "{\"id\":\"" + EscapeJsonString(fingering.id) + "\"";
        out += ",\"text\":\"" + EscapeJsonString(fingering.text) + "\"}";
    }
    out += "]}";
    return out;
}

std::string BridgeWriter::WriteSingleJson(const std::vector<const BridgePage *> &pages,
    const std::map<std::string, BridgeGlyphDef> &glyphs, const std::string &generator, const std::string &timemapJson,
    const BridgeMeta &meta, const std::vector<BridgeAlternateSequence> &sequences,
    const std::string &debugOptionsJson, const std::string &debugSource, const MIDIEventLog *midiLog,
    const BridgePitchPos *pitchPos, const BridgeMusic *music)
{
    const bool hasTimemap = !timemapJson.empty();
    const bool hasMeta = !meta.IsEmpty();
    const bool hasAlternates = !sequences.empty();
    const bool hasMidi = midiLog && !midiLog->events.empty();
    const bool hasPitchPos = pitchPos && !pitchPos->IsEmpty();
    const bool hasMusic = music && !music->IsEmpty();
    const bool hasDebug = !debugOptionsJson.empty();

    std::string out;
    out.reserve(1 << 20);
    out += "{\"manifest\":";
    out += WriteManifest(generator, static_cast<int>(pages.size()), hasTimemap, hasMeta, hasAlternates, hasDebug,
        hasMidi, hasPitchPos, hasMusic);
    out += ",\"glyphs\":";
    out += WriteGlyphs(glyphs);
    out += ",\"scene\":";
    out += WriteScene(pages);
    if (hasTimemap) {
        out += ",\"timemap\":";
        out += timemapJson;
    }
    if (hasMeta) {
        out += ",\"meta\":";
        out += WriteMeta(meta);
    }
    if (hasAlternates) {
        out += ",\"alternates\":";
        out += WriteAlternates(sequences);
    }
    if (hasMidi) {
        out += ",\"midi\":";
        out += WriteMidi(*midiLog);
    }
    if (hasPitchPos) {
        out += ",\"pitchpos\":";
        out += WritePitchPos(*pitchPos);
    }
    if (hasMusic) {
        out += ",\"music\":";
        out += WriteMusic(*music);
    }
    if (hasDebug) {
        out += ",\"debug\":{\"options\":";
        out += debugOptionsJson;
        out += ",\"source\":\"" + EscapeJsonString(debugSource) + "\"}";
    }
    out += '}';
    return out;
}

std::string BridgeWriter::WriteMusicJson(const std::string &timemapJson, const MIDIEventLog *midiLog,
    const BridgePitchPos *pitchPos, const BridgeMusic *music)
{
    const bool hasTimemap = !timemapJson.empty();
    const bool hasMidi = midiLog && !midiLog->events.empty();
    const bool hasPitchPos = pitchPos && !pitchPos->IsEmpty();
    const bool hasMusic = music && !music->IsEmpty();

    // Same keys and omit rules as the single JSON (§2.2), without manifest, glyphs or scene: this is
    // the document of renderToMusicJson (§2.10), which draws nothing.
    std::string out = "{";
    bool first = true;
    const auto openKey = [&out, &first](const char *name) {
        if (!first) out += ',';
        first = false;
        out += std::string("\"") + name + "\":";
    };
    if (hasTimemap) {
        openKey("timemap");
        out += timemapJson;
    }
    if (hasMidi) {
        openKey("midi");
        out += WriteMidi(*midiLog);
    }
    if (hasPitchPos) {
        openKey("pitchpos");
        out += WritePitchPos(*pitchPos);
    }
    if (hasMusic) {
        openKey("music");
        out += WriteMusic(*music);
    }
    out += '}';
    return out;
}

} // namespace vrv
