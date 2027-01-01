# Phase 09 Trust Recovery Drill

- Key rotation N=1 -> N=2 verified dual threshold: PASS (missing-old rejected: `threshold_not_met`)
- Expired remote refresh refused: PASS (`metadata_expired`)
- Rollback v2 -> v1 refused: PASS (`version_rollback`)
- Offline durability: previously verified installed bytes remain usable after metadata expiry.
