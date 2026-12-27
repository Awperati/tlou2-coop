// The address finder without the game: a program that is not the game must be refused, and then no address is given out.
// With arguments: version_test RULES TABLE EXE [ID] resolves an exe file; with ID its rules are left out first.
#include "version/game_version.h"
#include "version/image_file.h"
#include "version/resolver.h"
#include <cstdio>
#include <sstream>

int main(int argc, char** argv) {
    std::string why;
    if (argc < 4) {
        bool found = coop::FindGameAddresses(&why);
        printf("foreign program: %s (%.120s)\n", found ? "ACCEPTED" : "refused", why.c_str());
        return found || why.empty() || coop::GameAddress(0x1200770) != 0;
    }
    std::string rules = Slurp(argv[1]), all, line; bool skip = false;
    for (std::istringstream in(rules); std::getline(in, line);) {
        if (line[0] == 'A' || line[0] == 'O' || line[0] == 'R') skip = argc > 4 && line[0] != 'R' && line.find(argv[4]) == 2;
        if (!skip || line[0] == 'A' || line[0] == 'O') all += line + "\n";
    }
    resolve::Resolver r; auto image = MapExe(Slurp(argv[3]));
    if (!r.LoadRules(all, &why) || !r.LoadTable(Slurp(argv[2]), &why) || !r.Run({image.data(), image.size(), 0x140000000}, &why)) { printf("error: %s\n", why.c_str()); return 2; }
    int n = 0; for (auto& [id, x] : r.Addresses()) n += resolve::Usable(x.status);
    bool ok = r.Supported(&why);
    printf("version %s: %d addresses, %s %s\n", r.Version().c_str(), n, ok ? "supported" : "NOT supported:", why.c_str());
    return ok ? 0 : 1;
}
