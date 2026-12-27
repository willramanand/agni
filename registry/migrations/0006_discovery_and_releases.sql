-- Additive migration for package discovery, release policy state, download buckets,
-- documentation build state, package deprecations, security advisories, and audit logs.

CREATE TABLE IF NOT EXISTS catalog_corrections (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    package_name TEXT NOT NULL REFERENCES packages(name) ON DELETE CASCADE,
    field TEXT NOT NULL,
    corrected_value TEXT NOT NULL,
    previous_value TEXT NOT NULL DEFAULT '',
    origin TEXT NOT NULL,
    actor TEXT NOT NULL,
    status TEXT NOT NULL DEFAULT 'active' CHECK (status IN ('active', 'retired', 'rolled_back')),
    applied_at TEXT NOT NULL,
    retired_at TEXT,
    rolled_back_at TEXT
);
CREATE UNIQUE INDEX IF NOT EXISTS idx_catalog_corrections_active
    ON catalog_corrections(package_name, field) WHERE status = 'active';
CREATE INDEX IF NOT EXISTS idx_catalog_corrections_pkg
    ON catalog_corrections(package_name, applied_at);

CREATE TABLE IF NOT EXISTS download_buckets (
    bucket_date TEXT NOT NULL,
    package_name TEXT NOT NULL REFERENCES packages(name) ON DELETE CASCADE,
    version TEXT NOT NULL,
    download_count INTEGER NOT NULL CHECK (download_count >= 0),
    source TEXT NOT NULL DEFAULT 'edge_log',
    imported_at TEXT NOT NULL,
    PRIMARY KEY (bucket_date, package_name, version),
    FOREIGN KEY (package_name, version) REFERENCES versions(package_name, version) ON DELETE CASCADE
);
CREATE INDEX IF NOT EXISTS idx_download_buckets_pkg
    ON download_buckets(package_name, version, bucket_date);

CREATE TABLE IF NOT EXISTS doc_builds (
    package_name TEXT NOT NULL,
    version TEXT NOT NULL,
    state TEXT NOT NULL CHECK (state IN ('not_built', 'pending', 'building', 'ready', 'failed', 'unsupported')),
    compiler_version TEXT NOT NULL DEFAULT '',
    generator_version TEXT NOT NULL DEFAULT '',
    index_url TEXT,
    summary TEXT NOT NULL DEFAULT '',
    updated_at TEXT NOT NULL,
    PRIMARY KEY (package_name, version),
    FOREIGN KEY (package_name, version) REFERENCES versions(package_name, version) ON DELETE CASCADE
);

CREATE TABLE IF NOT EXISTS package_deprecations (
    package_name TEXT PRIMARY KEY REFERENCES packages(name) ON DELETE CASCADE,
    reason TEXT NOT NULL DEFAULT '',
    replacement_package TEXT,
    deprecated_by INTEGER REFERENCES users(id),
    deprecated_at TEXT NOT NULL,
    updated_at TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS advisories (
    id TEXT PRIMARY KEY,
    package_name TEXT NOT NULL,
    affected_versions TEXT NOT NULL,
    patched_versions TEXT,
    severity TEXT NOT NULL DEFAULT 'medium' CHECK (severity IN ('low', 'medium', 'high', 'critical')),
    title TEXT NOT NULL,
    summary TEXT NOT NULL DEFAULT '',
    reference_url TEXT,
    state TEXT NOT NULL CHECK (state IN ('reported', 'reviewed', 'draft', 'published', 'withdrawn')),
    published_at TEXT,
    withdrawn_at TEXT,
    updated_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_advisories_pkg_state ON advisories(package_name, state);

CREATE TABLE IF NOT EXISTS audit_logs (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    actor_user_id INTEGER REFERENCES users(id),
    token_id INTEGER REFERENCES tokens(id),
    actor_label TEXT NOT NULL DEFAULT '',
    action TEXT NOT NULL,
    package_name TEXT,
    version TEXT,
    detail_json TEXT NOT NULL DEFAULT '{}',
    ip_hash TEXT NOT NULL DEFAULT '',
    created_at TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_audit_logs_pkg_time ON audit_logs(package_name, created_at);
