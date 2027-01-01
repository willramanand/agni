# Agni Android Benchmark Comparison Report

- **Format**: `agni-android-bench-compare/1`
- **Overall Verdict**: **FAIL**
- **Architecture / CPU Family**: `x86_64` / `intel64 family 6 model 183 stepping 1, genuineintel`
- **Fixture SHA-256**: `ba03b572c7ed7c0076a2fda4af13f4e6babe3c0259ab291d4b93841da4649123`
- **Bootstrap**: 10000 resamples (seed `20261231`)

| Benchmark | Budget | Gate | Verdict | Detail |
|---|---|---|---|---|
| `B01-check-10k` | `B01` | hard | **pass** | p50: ci95_high (1.009814) <= limit (1.020000) (within budget); p95: ci95_high (1.009814) <= limit (1.050000) (within budget) |
| `B01-clean-dev-10k` | `B01` | hard | **inconclusive** | p50: ci95 [0.930200, 1.026933] straddles limit (1.020000); p95: ci95_high (1.026933) <= limit (1.050000) (within budget) |
| `B01-clean-o2-10k` | `B01` | hard | **inconclusive** | p50: ci95 [0.925830, 1.079466] straddles limit (1.020000); p95: ci95 [0.961504, 1.079466] straddles limit (1.050000) |
| `B01-leaf-edit-10k` | `B01` | hard | **fail** | p50: ci95 [0.924415, 1.103574] straddles limit (1.020000); p95: ci95_low (1.067699) > limit (1.050000) |
| `B02-desktop-noop-10k` | `B02` | hard | **fail** | p50_delta: ci95 [-0.048900, 32.888900] straddles limit (1.000000); p95_delta: ci95_low (8.653800) > limit (3.000000) |
| `B03-android-arm64-emit-obj` | `B03` | target | **inconclusive** | p50: ci95 [0.800087, 1.139052] straddles limit (1.056061) |
| `B04-warm-provider-resolution` | `B04` | mixed | **fail** | primary.p95=543.5501: ci95_low (433.437200) > limit (5.000000) |
| `B05-android-native-noop` | `B05` | mixed | **fail** | p95_delta: ci95_low (61.874900) > limit (10.000000) |
| `B07-cross-link-orchestration` | `B07` | target | **fail** | p50: ci95_low (2.023170) > limit (1.170343) |
