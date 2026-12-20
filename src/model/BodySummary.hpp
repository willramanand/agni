#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "base/Digest.hpp"
#include "model/BodyEffects.hpp"
#include "model/Function.hpp"
#include "model/SurfaceHash.hpp"

namespace Agni
{

struct SummaryReceiverView
{
    uint32_t m_FnIndex = 0;
    bool m_IsSynthesized = false;
    std::string m_LinkName;
    ReceiverView m_View;
};
struct SummaryFunction
{
    uint32_t m_Index = 0; // position in module.functions
    std::string m_Name;   // link name (checked on use)
    std::vector<bool> m_Replaces;
    // P2 b4 slice 2: the body's `{..}` bytes when it may be lexed lazily (end 0 =
    // none).
    uint32_t m_BodyStart = 0, m_BodyEnd = 0;
};
struct UnitSummary
{
    Digest m_Predict{}; // keyed digest of the check context + the unit's input
                        // before its bodies
    Digest m_Input{};   // the unit's CGU input digest after the borrow check
                        // (UnitInputDigest)
    Digest m_Source{};  // slice 2: keyed digest of the check context + the unit's
                        // path and text
    // The plain functions it skips, by index. P2 a4b: a plain function left out
    // is checked even when the unit takes its summary (an O2 CGU of another unit
    // copies its body).
    std::vector<SummaryFunction> m_Functions;
    // P2 a4b: the predictions of the units this unit's O2 CGUs copied bodies
    // from; each must be taken by a skipped unit of this build, else this unit's
    // CGUs would miss (copy keys).
    std::vector<Digest> m_Deps;
    // L4.2 (crux-summary-4): deterministic replayable effects recorded for this
    // unit's plain fns.
    std::vector<RecordedEffect> m_Effects;
    // L4.4 (crux-summary-5): upstream split surface deps consumed by this unit
    // for early cutoff.
    std::vector<SurfaceDependency> m_SurfaceDeps;
    // L-OWN.8 (crux-summary-5): package-internal inferred receiver views (local
    // summary only; excluded from external `interface_surface_hash` /
    // `SplitSurfaceHash`).
    std::vector<SummaryReceiverView> m_InferredViews;
};
struct SummaryFile
{
    std::vector<UnitSummary> m_Units;
};

} // namespace Agni
