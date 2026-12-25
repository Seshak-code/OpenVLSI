#include "layout/drc.h"

#include <map>
#include <sstream>
#include <tuple>

namespace layout {

namespace {
// Ruby's 'text'
std::string quoted(const std::string& s) {
    std::string out = "'";
    for (const char c : s) {
        if (c == '\'' || c == '\\') out += '\\';
        out += c == '\n' ? ' ' : c;
    }
    return out + "'";
}
}  // namespace

std::string rulesDeck(const Tech& t) {
    std::ostringstream o;
    o.precision(12);
    const double unit = t.metersPerDbu * 1e6;
    const auto um = [&](int64_t v) {
        std::ostringstream n;
        n << double(v) * unit << ".um";
        return n.str();
    };
    const auto real = [](double v, const char* of) {
        std::ostringstream n;
        n << v << of;
        return n.str();
    };
    o << "# The design rules of the kit " << t.kit << ", as its kit.json has them (by OpenVLSI)\nsource($in_gds)\nreport(" << quoted("Design rules of " + t.kit) << ", $report_file)\ndeep\n";
    std::map<std::string, std::string> of;  // a layer's name -> its variable
    for (const auto& l : t.layers) {
        const std::string v = "l" + std::to_string(of.size());
        if (of.emplace(l.name, v).second) o << v << " = polygons(" << l.layer << ", " << l.datatype << ")  # " << l.name << "\n";
    }
    const auto put = [&](const std::string& found, const std::string& name, const std::string& about) { o << found << ".output(" << quoted(name) << ", " << quoted(about) << ")\n"; };
    if (!t.anyAngle)
        for (const auto& l : t.layers)
            if (l.datatype == 0) put(of[l.name] + ".ongrid(" + um(t.grid) + ")", l.name + ".grid", l.name + " has a corner off the " + real(double(t.grid) * unit, " um") + " grid");
    const auto width = [&](const std::string& l, const std::string& v, const std::string& name, const std::string& about) { put(of[l] + ".width(" + v + ")", name, about); };
    for (const auto& m : t.metals) {
        width(m.name, um(m.minWidth), m.name + ".width", m.name + " narrower than " + real(double(m.minWidth) * unit, " um"));
        put(of[m.name] + ".space(" + um(m.minSpace) + ")", m.name + ".space", m.name + " closer to " + m.name + " than " + real(double(m.minSpace) * unit, " um"));
        // a wide shape is what is left of it shrunk and grown again
        if (m.wideOver) {
            const std::string w = of[m.name] + "w", v = um(m.wideSpace);
            o << w << " = " << of[m.name] << ".merged.sized(-" << um(m.wideOver) << " / 2).sized(" << um(m.wideOver) << " / 2)\n";
            put("(" + w + ".separation(" + of[m.name] + ".merged.not_interacting(" + w + "), " + v + ") + " + w + ".space(" + v + "))", m.name + ".wide",
                m.name + " wider than " + real(double(m.wideOver) * unit, " um") + " closer than " + real(double(m.wideSpace) * unit, " um"));
        }
        if (m.minArea) put(of[m.name] + ".merged.with_area(0, " + real(double(m.minArea) * unit * unit, ".um2") + ")", m.name + ".area", "a piece of " + m.name + " smaller than " + real(double(m.minArea) * unit * unit, " um2"));
    }
    // around: at least that on every side, and at least `cap` on two that face each other
    const auto enclosed = [&](const std::string& cut, const std::string& by, const std::string& around, const std::string& cap, bool caps, const std::string& name, const std::string& about) {
        put(of[cut] + ".not_inside(" + of[by] + ".merged)", name, cut + " not covered by " + by);
        put(of[cut] + ".enclosed(" + of[by] + ".merged, " + around + ", projection)", name, about);
        // grown that much one way, or the other, the cut is still in the metal. (KLayout's two_opposite_sides_allowed judges a side piece by piece: a cut half over a wider pad would fail)
        const auto grown = [&](const std::string& by2) { return of[cut] + ".merged.sized(" + by2 + ").raw.inside(" + of[by] + ".merged)"; };
        if (caps) put(of[cut] + ".merged.not_inside((" + grown(cap + ", 0") + " + " + grown("0, " + cap) + ").merged)", name + "cap", about + ", and less than " + cap + " at both ends");
    };
    for (const auto& v : t.vias) {
        put("(" + of[v.name] + ".merged.without_bbox_width(" + um(v.cut) + ") + " + of[v.name] + ".merged.without_bbox_height(" + um(v.cut) + "))", v.name + ".size", "a cut of " + v.name + " that is not " + real(double(v.cut) * unit, " um") + " each way");
        put(of[v.name] + ".space(" + um(v.space) + ")", v.name + ".space", "cuts of " + v.name + " closer than " + real(double(v.space) * unit, " um"));
        for (const auto& [m, around, cap] : {std::tuple{t.metals[size_t(v.lower)].name, v.enclosureLower, v.endcapLower}, {t.metals[size_t(v.upper)].name, v.enclosureUpper, v.endcapUpper}})
            enclosed(v.name, m, um(around), um(cap), cap > around, v.name + ".in." + m, v.name + " less than " + real(double(around) * unit, " um") + " inside " + m);
    }
    for (const auto& r : t.rules) {
        const std::string a = of[r.layer], b = r.other.empty() ? "" : of[r.other], v = real(r.value, ".um"), about = r.about.empty() ? r.name + ": " + r.check + " of " + r.layer + (r.other.empty() ? "" : " and " + r.other) : r.about;
        if (r.check == "width") width(r.layer, v, r.name, about);
        else if (r.check == "space") put(a + ".space(" + v + ")", r.name, about);
        else if (r.check == "area") put(a + ".merged.with_area(0, " + real(r.value, ".um2") + ")", r.name, about);
        else if (r.check == "size") put("(" + a + ".merged.without_bbox_width(" + v + ") + " + a + ".merged.without_bbox_height(" + v + "))", r.name, about);
        else if (r.check == "enclosure") put(a + ".not_inside(" + b + ".merged)", r.name, about), put(a + ".enclosed(" + b + ".merged, " + v + ", projection)", r.name, about);
        else if (r.check == "extension") put(a + ".merged.enclosing(" + b + ".merged, " + v + ", projection)", r.name, about);
        else if (r.check == "separation") put(a + ".separation(" + b + ", " + v + ")", r.name, about), put("(" + a + " & " + b + ")", r.name, about);
        else if (r.check == "overlap") put(a + ".overlap(" + b + ", " + v + ", projection)", r.name, about);
        else if (r.check == "inside") put("(" + a + " - " + b + ")", r.name, about);
        else if (r.check == "forbidden") put("(" + a + " & " + b + ")", r.name, about);
    }
    return o.str();
}

}  // namespace layout
