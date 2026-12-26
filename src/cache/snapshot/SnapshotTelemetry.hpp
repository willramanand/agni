#pragma once
#include <cstdint>

namespace Agni
{

struct SnapshotTelemetry
{
    // P06.1 outcome counters (all emitted under 0.2-detail "snapshots.outcomes")
    uint64_t m_Disabled = 0;
    uint64_t m_Ineligible = 0;
    uint64_t m_Absent = 0;
    uint64_t m_ContextMismatch = 0;
    uint64_t m_UpstreamMismatch = 0;
    uint64_t m_SourceMismatch = 0;
    uint64_t m_Warnings = 0;
    uint64_t m_DeserializationError = 0;
    uint64_t m_HydrateFailed = 0;
    uint64_t m_ReclaimFailed = 0;
    uint64_t m_AcceptedStd = 0;
    uint64_t m_AcceptedPkg = 0;
    uint64_t m_PublishedPkg = 0;

    // P06.1 & P06.3-P06.5 work & timing metrics
    uint64_t m_AttemptedUnits = 0;
    uint64_t m_ConsumedUnits = 0;
    uint64_t m_SourceBytes = 0;
    uint64_t m_BytesDecoded = 0;
    uint64_t m_ReplaceBitAstDecodesAvoided = 0;
    uint64_t m_DagPackages = 0;
    uint64_t m_DagLevels = 0;
    uint64_t m_PhysicalValidationsReused = 0;
    double m_LookupMs = 0.0;
    double m_HydrateMs = 0.0;
    double m_FallbackMs = 0.0;
    double m_SerializeMs = 0.0;
    double m_ReparseMs = 0.0;
};

} // namespace Agni
