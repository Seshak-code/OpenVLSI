// test_crosstalk: flow/crosstalk on a SPEF by hand: the capacitances and neighbours it reads, the factors for equal and unequal edges, for windows that
// meet and do not (across the clock's period too), the file it writes, and a bump against its closed form
#include "flow/crosstalk.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <unistd.h>

static int g_fail = 0;
static void check(bool ok, const std::string& what) {
    std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) ++g_fail;
}
static bool near(double a, double b) { return std::abs(a - b) < 1e-9 * std::max(1.0, std::abs(b)); }

int main() {
    // a: 2 fF to ground and 3 fF to b, by a node of b's; b: 1 fF, 3 fF back to a, by a's pin, and 4 fF to c
    const char* text = "*SPEF \"x\"\n*C_UNIT 1 FF\n*R_UNIT 1 KOHM\n*NAME_MAP\n*1 a\\[0\\]\n*2 b\n*3 c\n*9 u1\n*8 u2\n\n"
                       "*D_NET *1 5\n*CONN\n*I *9:Y O *D inv\n*I *8:A I *D inv\n*CAP\n1 *9:Y 2\n2 *9:Y *2:7 3\n*RES\n1 *9:Y *8:A 0.2\n*END\n\n"
                       "*D_NET *2 8\n*CONN\n*I *8:Y O *D inv\n*CAP\n1 *2:7 1\n2 *2:7 *9:Y 3\n3 *8:Y *3 4\n*RES\n1 *8:Y *2:7 0.1\n*END\n\n"
                       "*D_NET *3 4\n*CONN\n*P *3 I\n*CAP\n1 *3 *8:Y 4\n*RES\n*END\n";
    const auto dir = std::filesystem::temp_directory_path() / ("crosstalk" + std::to_string(::getpid()));
    std::filesystem::create_directories(dir);
    const std::string file = (dir / "x.spef").string();
    std::ofstream(file) << text;
    const flow::Spef s = flow::readSpef(file);
    check(s.nets.size() == 3 && s.nets[0].name == "a[0]" && near(s.nets[0].ground, 2e-3) && near(s.nets[0].total(), 5e-3) && near(s.nets[0].resistance, 200) && s.nets[0].coupling.size() == 1 &&
              s.nets[0].coupling[0].first == 1 && s.nets[1].coupling.size() == 2 && s.nets[1].coupling[0].first == 0 && s.nets[1].coupling[1].first == 2,
          "a SPEF's nets, by name, with their capacitance in pF, their wires in ohm and their neighbours");

    const auto net = [](double from, double to, double slew) { return flow::Switching{{from, to}, {from, to}, {slew, slew}, {slew, slew}, 3000, 4000, 1e-3, true, false}; };
    std::map<std::string, flow::Switching> at{{"a[0]", net(1, 1.1, 0.06)}, {"b", net(1, 1.1, 0.06)}, {"c", net(3, 3.1, 0.06)}};
    auto f = flow::factors(s, at, 10, true);
    check(near(f.late[0], (2 + 3 * 2) / 5.0) && near(f.early[0], 2 / 5.0), "a neighbour of equal edges at the same time counts twice against it and not at all with it");
    check(near(f.late[1], (1 + 3 * 2 + 4) / 8.0) && near(f.late[2], 1), "one whose window does not meet it counts as it is");
    f = flow::factors(s, at, 2, true);
    check(near(f.late[1], (1 + 3 * 2 + 4 * 2) / 8.0), "with a 2 ns clock, 3 ns is 1 ns: they meet");
    f = flow::factors(s, at, 10, false);
    check(near(f.late[1], (1 + 3 * 2 + 4 * 2) / 8.0), "without windows, every neighbour counts");
    at["b"] = net(1, 1.1, 0.006);
    f = flow::factors(s, at, 10, true);
    check(near(f.late[0], (2 + 3 * 3) / 5.0) && f.early[0] == 0, "a neighbour ten times as fast counts three times over; the earliest stops at none");
    at["b"].switches = false;
    f = flow::factors(s, at, 10, true);
    check(near(f.late[0], 1) && near(f.early[0], 1), "a constant neighbour is a grounded one");

    std::ostringstream out;
    flow::writeSpef(s, {2, 1, 0.5}, out);
    const std::string again = (dir / "y.spef").string();
    std::ofstream(again) << out.str();
    const flow::Spef y = flow::readSpef(again);
    check(near(y.nets[0].total(), 10e-3) && near(y.nets[1].total(), 8e-3) && near(y.nets[2].total(), 2e-3) && y.nets[0].resistance == s.nets[0].resistance && out.str().find("*D_NET *1 10") != std::string::npos,
          "the SPEF it writes has each net's capacitances by its factor, and nothing else changed");

    // b still low, a and c rising: only a's window holds a's start. r = 0.4 * 3000 + 100/2, tau = r (8 fF + 1 fF), a's ramp 0.06 / 0.6 = 0.1 ns
    at["b"] = net(5, 5.1, 0.06);
    const auto b = flow::bumps(s, at, 10);
    const double r = 1250, tau = r * 9e-6, high = 0.5 * 4000 + 50, tauHigh = high * 9e-6;
    double worst = 0;
    for (const auto& [ohm, t] : {std::pair{r, tau}, std::pair{high, tauHigh}}) worst = std::max(worst, ohm * 4e-6 / 0.1 * (1 - std::exp(-0.1 / t)));
    const auto it = std::find_if(b.begin(), b.end(), [](const flow::Bump& x) { return x.net == 1; });
    check(it != b.end() && near(it->peak, worst) && it->from == std::vector<int>{2}, "a bump is the coupled ramp into the held driver, of the neighbours that switch together: the larger alone here");

    bool threw = false;
    std::ofstream(file) << "*SPEF \"x\"\n*D_NET *1 5\n*END\n";
    try {
        flow::readSpef(file);
    } catch (const std::exception&) {
        threw = true;
    }
    check(threw, "a SPEF with no units is refused");
    std::filesystem::remove_all(dir);
    std::printf("%s (%d failures)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
