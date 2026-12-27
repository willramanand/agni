export const PACKAGE_TABS = [
  "overview",
  "docs",
  "features",
  "dependencies",
  "dependents",
  "versions",
  "source",
] as const;

export type PackageTab = (typeof PACKAGE_TABS)[number];

export function isPackageTab(value: string | undefined): value is PackageTab {
  return Boolean(value && (PACKAGE_TABS as readonly string[]).includes(value));
}

export function isIndexablePackageTab(tab: PackageTab | undefined): boolean {
  return !tab || tab === "overview";
}
