-- Hardening: GitHub account creation age, query indexes, and reverse dependency index.
ALTER TABLE users ADD COLUMN github_created_at TEXT;

CREATE INDEX IF NOT EXISTS idx_packages_updated ON packages(updated_at);
CREATE INDEX IF NOT EXISTS idx_users_login_lower ON users(lower(github_login));

CREATE TABLE IF NOT EXISTS reverse_deps (
    dep_name TEXT NOT NULL,
    package_name TEXT NOT NULL REFERENCES packages(name) ON DELETE CASCADE,
    version TEXT NOT NULL,
    PRIMARY KEY (dep_name, package_name, version)
);
CREATE INDEX IF NOT EXISTS idx_reverse_deps_dep ON reverse_deps(dep_name);

-- Backfill reverse_deps from existing versions.deps_json arrays.
INSERT OR IGNORE INTO reverse_deps (dep_name, package_name, version)
SELECT
    COALESCE(json_extract(j.value, '$.package'), json_extract(j.value, '$.name')) AS dep_name,
    v.package_name,
    v.version
FROM versions v,
     json_each(CASE WHEN json_valid(v.deps_json) AND json_type(v.deps_json) = 'array' THEN v.deps_json ELSE '[]' END) j
WHERE COALESCE(json_extract(j.value, '$.package'), json_extract(j.value, '$.name')) IS NOT NULL
  AND COALESCE(json_extract(j.value, '$.registry'), '') = ''
  AND COALESCE(json_extract(j.value, '$.package'), json_extract(j.value, '$.name')) != v.package_name;
