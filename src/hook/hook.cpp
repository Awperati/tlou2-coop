#include "hook.h"
#include <cstring>
#include "Zydis.h"

namespace hook {
namespace {
struct Decoder {
    ZydisDecoder d;
    Decoder() { ZydisDecoderInit(&d, ZYDIS_MACHINE_MODE_LONG_64, ZYDIS_STACK_WIDTH_64); }
    bool Next(const uint8_t* p, size_t n, ZydisDecodedInstruction& i) const { return ZYAN_SUCCESS(ZydisDecoderDecodeInstruction(&d, nullptr, p, n, &i)); }
};
bool Rel32(uint64_t next, uint64_t to, uint8_t* out) {
    int64_t v = static_cast<int64_t>(to - next);
    if (v != static_cast<int32_t>(v)) return false;
    int32_t s = static_cast<int32_t>(v);
    std::memcpy(out, &s, 4);
    return true;
}
bool IsBranch(const ZydisDecodedInstruction& i) { return i.raw.imm[0].is_relative; }
}  // namespace

const char* Name(Status s) {
    static const char* n[] = {"ok", "bad code", "already hooked", "too short", "unmovable", "jumps back", "too far", "write failed"};
    return n[static_cast<int>(s)];
}

Plan Prepare(const uint8_t* code, size_t size, uint64_t at, uint64_t slot, uint64_t hook) {
    static const Decoder dec;
    Plan p;
    auto fail = [&](Status s) { p.status = s; return p; };
    std::memcpy(p.slot, &hook, 8);
    const uint8_t relay[6] = {0xFF, 0x25, 0xF2, 0xFF, 0xFF, 0xFF};   // jmp [slot]
    std::memcpy(p.slot + 8, relay, 6);
    p.slot[14] = p.slot[15] = 0xCC;
    size_t out = kEntry, in = 0;
    bool ended = false;
    ZydisDecodedInstruction i;
    while (in < kPatch) {
        if (ended) {   // only padding may follow the end of a short function
            if (in < size && code[in] == 0xCC) { ++in; continue; }
            return fail(Status::TooShort);
        }
        if (in >= size) return fail(Status::TooShort);
        if (!dec.Next(code + in, size - in, i)) return fail(Status::BadCode);
        const uint64_t next = at + in + i.length;
        const bool jump = i.meta.category == ZYDIS_CATEGORY_UNCOND_BR;
        if (in == 0 && jump) return fail(Status::AlreadyHooked);
        if (in == 0 && i.length == 10 && code[0] == 0x48 && code[1] == 0xB8 && size >= 12 && code[10] == 0xFF && code[11] == 0xE0) return fail(Status::AlreadyHooked);   // mov rax, imm64; jmp rax
        // A call that returns into the replaced bytes: a thread inside it would come back to the new jump.
        if (i.meta.category == ZYDIS_CATEGORY_CALL && in + i.length < kPatch) return fail(Status::Unmovable);
        uint8_t* o = p.slot + out;
        if (IsBranch(i)) {
            const uint64_t to = next + static_cast<uint64_t>(i.raw.imm[0].value.s);
            if (to > at && to < at + kPatch) return fail(Status::JumpsBack);
            size_t head;
            if (i.meta.category == ZYDIS_CATEGORY_CALL) { o[0] = 0xE8; head = 1; }
            else if (jump) { o[0] = 0xE9; head = 1; }
            else if (i.meta.category == ZYDIS_CATEGORY_COND_BR && (i.opcode_map == ZYDIS_OPCODE_MAP_0F ? (i.opcode & 0xF0) == 0x80 : (i.opcode & 0xF0) == 0x70)) { o[0] = 0x0F; o[1] = 0x80 | (i.opcode & 0x0F); head = 2; }
            else return fail(Status::Unmovable);   // loop, jrcxz, xbegin: no long form
            if (!Rel32(slot + out + head + 4, to, o + head)) return fail(Status::TooFar);
            out += head + 4;
        } else {
            std::memcpy(o, code + in, i.length);
            if (i.attributes & ZYDIS_ATTRIB_IS_RELATIVE) {
                if (i.raw.disp.size != 32) return fail(Status::Unmovable);
                if (!Rel32(slot + out + i.length, next + static_cast<uint64_t>(i.raw.disp.value), o + i.raw.disp.offset)) return fail(Status::TooFar);
            }
            out += i.length;
        }
        in += i.length;
        ended = jump || i.meta.category == ZYDIS_CATEGORY_RET || i.mnemonic == ZYDIS_MNEMONIC_INT3 || i.mnemonic == ZYDIS_MNEMONIC_UD2;
    }
    // Anything later in the function that jumps into the replaced bytes?
    for (size_t k = in; k < size;) {
        if (!dec.Next(code + k, size - k, i)) { ++k; continue; }
        if (IsBranch(i)) {
            const uint64_t to = at + k + i.length + static_cast<uint64_t>(i.raw.imm[0].value.s);
            if (to > at && to < at + kPatch) return fail(Status::JumpsBack);
        }
        k += i.length;
    }
    p.slot[out] = 0xE9;
    if (!Rel32(slot + out + 5, at + in, p.slot + out + 1)) return fail(Status::TooFar);
    p.patch[0] = 0xE9;
    if (!Rel32(at + kPatch, slot + 8, p.patch + 1)) return fail(Status::TooFar);
    p.stolen = in;
    p.slotSize = out + 5;
    p.status = Status::Ok;
    return p;
}

Status Install(void* target, size_t size, void* hook, void* slot, WriteCode write, Hook* out) {
    auto* t = static_cast<uint8_t*>(target);
    Plan p = Prepare(t, size, reinterpret_cast<uint64_t>(target), reinterpret_cast<uint64_t>(slot), reinterpret_cast<uint64_t>(hook));
    if (p.status != Status::Ok) return p.status;
    std::memcpy(slot, p.slot, p.slotSize);
    std::memcpy(out->original, t, kPatch);
    out->call = static_cast<uint8_t*>(slot) + kEntry;
    if (!write(t, p.patch, kPatch)) return Status::WriteFailed;
    out->target = t;
    return Status::Ok;
}
bool Remove(Hook& h, WriteCode write) {
    if (!h.target || !write(h.target, h.original, kPatch)) return false;
    h.target = nullptr;
    return true;
}
}  // namespace hook
