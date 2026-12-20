#pragma once
#include "context.h"
#include "decode.h"

namespace fastarm {

struct NeonTransfer {
    unsigned d, structures, registers, stride, bytes, alignment, lane;
    bool single, replicate;  // single structure: one lane or broadcast to all lanes

    unsigned Size() const { return structures * (single ? bytes : 8 * registers); }
};

bool DecodeNeonTransfer(std::uint32_t word, NeonTransfer& t);
bool ExecuteNeon(Context& ctx, std::uint32_t word);
bool NeonMove(VfpState& file, std::uint32_t word, std::uint32_t& core);

// The encoding families are contiguous. Long and narrow operations use the smaller
// element width, so their source/destination widths are unambiguous even with overlap.
enum class NeonOp {
    Invalid,
    HAdd,
    QAdd,
    RHAdd,
    HSub,
    QSub,
    Gt,
    Ge,
    Shl,
    QShl,
    RShl,
    QRShl,
    Max,
    Min,
    Abd,
    Aba,
    Add,
    Sub,
    Test,
    Eq,
    Mla,
    Mls,
    Mul,
    PMul,
    PMax,
    PMin,
    QDMulH,
    QRDMulH,
    PAdd,
    And,
    Bic,
    Orr,
    Orn,
    Eor,
    Bsl,
    BitInsert,
    Bif,
    AddL,
    AddW,
    SubL,
    SubW,
    AddHN,
    Abal,
    SubHN,
    Abdl,
    Mlal,
    QDMlal,
    Mlsl,
    QDMlsl,
    Mull,
    QDMull,
    PMull,
    Shr,
    Sra,
    RShr,
    RSra,
    Sri,
    ShlImm,
    Sli,
    QShlu,
    QShlImm,
    ShrN,
    QShruN,
    QShrN,
    Shll,
    Rev,
    PadDL,
    Cls,
    Clz,
    Cnt,
    Mvn,
    PadAL,
    QAbs,
    QNeg,
    GtZ,
    GeZ,
    EqZ,
    LeZ,
    LtZ,
    Abs,
    Neg,
    Swp,
    Trn,
    Uzp,
    Zip,
    MovN,
    QMovUN,
    QMovN,
    Ext,
    Tbl,
    Tbx,
    Dup,
    Imm,
    OrrImm,
    BicImm,
    Recpe,
    Rsqrte,
    FAdd,
    FSub,
    FPAdd,
    FAbd,
    FMla,
    FMls,
    FMul,
    FEq,
    FGe,
    FGt,
    FACge,
    FACgt,
    FMax,
    FMin,
    FPMax,
    FPMin,
    Recps,
    Rsqrts,
    FGtZ,
    FGeZ,
    FEqZ,
    FLeZ,
    FLtZ,
    FAbs,
    FNeg,
    FRecpe,
    FRsqrte,
    FromHalf,
    ToHalf,
    FromFixed,
    ToFixed
};

struct NeonFields {
    NeonOp op = NeonOp::Invalid;
    unsigned d = 0, n = 0, m = 0;  // D register indices
    unsigned bits = 0, count = 0;  // narrowest lane and number of results
    unsigned shift = 0;            // shift amount, scalar lane, or table length in bytes
    bool u = false, round = false, scalar = false;
    std::uint64_t immediate = 0;
};

NeonFields DecodeNeon(std::uint32_t w);
std::uint32_t NeonFloat(const NeonFields& f, std::uint32_t x, std::uint32_t y, std::uint32_t acc, std::uint32_t& fpscr);
}  // namespace fastarm
