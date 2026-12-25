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
    o << "# A kit's design rules, as its kit.json has them (by OpenVLSI)\nsource($in_gds)\nreport(" << quoted("Design rules of " + t.kit) << ", $report_file)\ndeep\n";
    std::map<std::string, std::string> of;  // a layer's name -> its variable
    for (const auto& l : t.layers) {
        const std::string v = "l" + std::to_string(of.size());
        if (of.emplace(l.name, v).second) o << v << " = polygons(" << l.layer << ", " << l.datatype << ")  # " << l.name << "\n";
    }
    const auto put = [&](const std::string& found, const std::string& name, const std::string& about) { o << found << ".output(" << quoted(name) << ", " << quoted(about) << ")\n"; };
    if (!t.anyAngle)
        for (const auto& l : t.layers)
            if (l.name.find('.') == std::string::npos) put(of[l.name] + ".ongrid(" + um(t.grid) + ")", l.name + ".grid", l.name + " has a corner off the " + real(double(t.grid) * unit, " um") + " grid");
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

std::string boxesDeck(const Tech& t, const std::map<std::string, std::vector<std::string>>& boxes, const std::set<std::string>& transistors) {
    std::ostringstream o;
    o << "# The wiring between a layout's generated devices, for the process " << quoted(t.name) << " (by OpenVLSI)\nsource($input)\nreport_lvs($report)\nschematic($schematic)\n"
         "target_netlist($target_netlist, write_spice(true, false))\ndeep\n";
    for (size_t m = 0; m < t.metals.size(); ++m) {
        const auto [layer, datatype] = t.metals[m].layer;
        o << "m" << m << " = polygons(" << layer << ", " << datatype << ")\nt" << m << " = labels(" << layer << ", " << t.textDatatype << ")\n";
    }
    for (size_t v = 0; v < t.vias.size(); ++v) o << "c" << v << " = polygons(" << t.vias[v].cutLayer.first << ", " << t.vias[v].cutLayer.second << ")\n";
    for (size_t m = 0; m < t.metals.size(); ++m) o << "connect(m" << m << ", t" << m << ")\n";
    for (size_t v = 0; v < t.vias.size(); ++v) o << "connect(m" << t.vias[v].lower << ", c" << v << ")\nconnect(c" << v << ", m" << t.vias[v].upper << ")\n";
    o << "netlist\nboxes = [";
    bool first = true;
    for (const auto& [name, terminals] : boxes) {
        o << (first ? "[" : ", [") << quoted(name) << ", [", first = false;
        for (size_t k = 0; k < terminals.size(); ++k) o << (k ? ", " : "") << quoted(terminals[k]);
        o << "]]";
    }
    // A box's pins are its named nets; several of one name are one terminal, which whoever wires it joins
    o << "]\nboxes.each do |name, terminals|\n"
         "  c = netlist.circuit_by_name(name)\n"
         // One the layout has none of is put there, unused: else align takes the schematic's apart as unknown, and a device of the wrong size would go unseen
         "  unless c\n"
         "    c = RBA::Circuit::new\n"
         "    c.name = name\n"
         "    terminals.each { |t| c.create_pin(t) }\n"
         "    netlist.add(c)\n"
         "    next\n"
         "  end\n"
         "  c.each_pin.to_a.reject { |p| p.name.to_s.empty? }.group_by { |p| p.name }.each do |n, group|\n"
         "    keep = group[0]\n"
         "    group[1..-1].each do |more|\n"
         "      c.each_ref do |sc|\n"
         "        a, b = sc.net_for_pin(keep.id), sc.net_for_pin(more.id)\n"
         "        if a && b then sc.circuit.join_nets(a, b) unless a == b\n"
         "        elsif b then sc.connect_pin(keep.id, b)\n"
         "        end\n"
         "        sc.disconnect_pin(more.id)\n"
         "      end\n"
         "      c.remove_pin(more.id)\n"
         "    end\n"
         "  end\n"
         "end\n"
         "[netlist, schematic].each { |nl| nl.each_circuit.map(&:name).select { |n| boxes.any? { |b, _| b.casecmp?(n) } }.each { |n| nl.blank_circuit(n) } }\n";
    for (const auto& name : transistors) o << "equivalent_pins(" << quoted(name) << ", \"S\", \"D\")\n";
    // cells the schematic does not have (ties, guard rings, a designer's own grouping) are taken apart
    o << "align\n[netlist, schematic].each { |nl| nl.make_top_level_pins; nl.each_circuit { |c| c.purge_nets_keep_pins } }\ncompare\n";
    return o.str();
}

}  // namespace layout
