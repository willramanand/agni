-- Store extracted package README.md (up to 256 KiB) for display on package detail pages.
ALTER TABLE packages ADD COLUMN readme_md TEXT NOT NULL DEFAULT '';
ALTER TABLE versions ADD COLUMN readme_md TEXT NOT NULL DEFAULT '';
