#ifndef AGNI_SRC_SOURCE_INPUT_PROBE_H_
#define AGNI_SRC_SOURCE_INPUT_PROBE_H_

#include <string>

namespace crux {

// P1c 15 (D42): one filesystem fact the frontend's result depends on (import
// probes, negative lookups included; canonical paths), logged while loading and
// replayed by the no-op fast path.
struct InputProbe {
  enum Kind : char {
    Exists = 'e',
    Regular = 'r',
    Directory = 'd',
    Canonical = 'c',
    WeaklyCanonical = 'w',
    Equivalent = 'q',  // path and other name the same file
    DirListing =
        'l'  // sorted immediate entries + type tags digest of directory
  };
  Kind kind = Exists;
  // Paths as UTF-8 bytes (probe_path_bytes); `other` only for Equivalent.
  std::string path, other;
  // "1" / "0" for the predicates, the path's UTF-8 bytes for the canonical
  // kinds, "!" when the query failed.
  std::string result;
  bool operator==(const InputProbe&) const = default;
};

}  // namespace crux

#endif  // AGNI_SRC_SOURCE_INPUT_PROBE_H_
