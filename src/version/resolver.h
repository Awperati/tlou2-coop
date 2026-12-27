// Finds game functions, globals and object positions by rules instead of fixed addresses.
// Works on an image laid out as in memory: a mapped file here, the main module inside the game.
// Reads only inside the image and never calls or writes game code.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace resolve {

struct Image { const uint8_t* data = nullptr; size_t size = 0; uint64_t base = 0; };   // base: what pointers in the image are relative to

enum class Status { Missing, Conflict, TooFewSources, Weak, Ok, Proposed, Table };
// Weak: one piece of evidence only, nothing to check it against.
// Table: no rule, but confirmed for exactly this game version in table.txt. Proposed: in the table, but not confirmed; not usable.
inline bool Usable(Status s) { return s == Status::Ok || s == Status::Weak || s == Status::Table; }
const char* Name(Status s);

struct Result {
    Status status = Status::Missing;
    uint32_t value = 0;      // RVA, or the position inside the object
    int agree = 0, total = 0;
    std::string kinds;       // rule kinds that agreed: N S V C I D T M K P (letters: see make_resolver_rules.py)
};

class Resolver {
public:
    bool LoadRules(std::string_view text, std::string* error);
    // Values for what no rule finds, one column per game version (table.txt). Optional.
    bool LoadTable(std::string_view text, std::string* error);
    bool acceptProposals = false;    // for test builds only: treat unconfirmed table values as confirmed
    const std::string& Version() const { return version_; }    // the table's name for the running game; empty if it has no column
    bool Run(const Image& image, std::string* error);
    const Result& Address(uint32_t id) const;     // id: the address in game version 1.0
    const Result& Position(const std::string& id) const;    // id: object type and position in game version 1.0, e.g. "Player+21796"
    // Usable only if every address and position the feature needs is Usable. `why` names the first that is not.
    // Everything the mod needs was found. If false, the mod must not start: no hook, no change in the game, only a message. `why` lists what is missing, for the log.
    bool Supported(std::string* why) const;
    bool Feature(const std::string& name, std::string* why) const;   // for reports only
    const std::map<uint32_t, Result>& Addresses() const { return addresses_; }
    const std::map<std::string, Result>& Positions() const { return positions_; }
    std::vector<std::string> Features() const;
    uint32_t FunctionSize(uint32_t rva) const;    // first part only; without a table entry: up to the padding
    std::vector<uint32_t> Functions() const;
    static constexpr int kMinPositionSources = 3;

private:
    struct Pattern { std::vector<int16_t> bytes; int at = -1; };
    struct Rule { char type = 0, anchorKind = 0; std::string text, other; uint64_t hash = 0; Pattern a, b; int number = 0, width = 4; std::vector<uint32_t> fields; };
    struct Span { uint32_t begin, end, primary; };
    struct Section { uint32_t rva = 0, size = 0; };
    static constexpr uint32_t kNone = 0, kAmbiguous = 0xFFFFFFFF;

    static bool ParsePattern(std::string_view s, Pattern& out);
    bool ParseImage(std::string* error);
    void Index();
    uint32_t Primary(uint32_t rva) const;
    uint32_t End(uint32_t function) const;
    uint32_t WholeEnd(uint32_t function) const;   // with the parts that follow directly
    uint32_t Anchor(const Rule& r) const;
    uint32_t TableNeighbor(uint32_t function, int distance) const;
    uint32_t ByFields(const std::vector<uint32_t>& fields) const;
    uint32_t FindIn(uint32_t begin, uint32_t end, const Pattern& p) const;
    uint32_t Follow(uint32_t function, const Pattern& p) const;
    uint32_t Rip(uint64_t dispAt) const;
    bool Match(uint64_t at, const Pattern& p) const;
    uint32_t U32(uint64_t rva) const;
    uint64_t U64(uint64_t rva) const;

    struct Version_ { std::string name; uint32_t stamp = 0, size = 0; };
    struct Cell { bool known = false, confirmed = false; uint32_t value = 0; };
    static std::string AddressKey(uint32_t id);
    const Cell* TableCell(const std::string& id) const;
    void FromTable(const std::string& id, Result& out) const;

    std::vector<Version_> versions_;
    std::map<std::string, std::vector<Cell>> table_;
    std::string version_; int column_ = -1;
    Image img_;
    Section text_, rdata_, pdata_;
    std::vector<Span> spans_;
    std::map<uint32_t, std::vector<Rule>> addressRules_;
    std::map<std::string, std::vector<Rule>> positionRules_;
    std::map<std::string, std::vector<std::string>> features_;
    std::unordered_map<uint64_t, std::vector<uint32_t>> twins_;     // script name hash used by several functions
    std::unordered_map<uint64_t, uint32_t> natives_, objects_;      // script name hash -> function / its object
    std::unordered_map<std::string, uint32_t> strings_;             // text -> the only function that uses it
    std::unordered_map<const Pattern*, uint32_t> hits_;             // whole-exe pattern -> its only match
    std::map<uint32_t, Result> addresses_;
    std::map<std::string, Result> positions_;
};

}  // namespace resolve
