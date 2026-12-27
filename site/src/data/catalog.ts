import rawCatalog from "./registry-catalog.json";
import { createCatalogLoader, validateCatalog, type RegistryCatalog } from "../lib/search.ts";

const validated = validateCatalog(rawCatalog);

export const PINNED_CATALOG: RegistryCatalog = validated ?? {
  schema_version: 1,
  source: "empty-fallback",
  packages: [],
};

export const catalogLoader = createCatalogLoader({
  fallback: PINNED_CATALOG,
});
