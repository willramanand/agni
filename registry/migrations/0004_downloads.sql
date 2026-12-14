-- Track package and per-version archive download counts.
ALTER TABLE packages ADD COLUMN downloads INTEGER NOT NULL DEFAULT 0;
ALTER TABLE versions ADD COLUMN downloads INTEGER NOT NULL DEFAULT 0;
