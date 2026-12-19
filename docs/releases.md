# Releases and deployment

## Compiler

Pushes to main run both Linux x64 shards and check the homepage programs with the built compiler. After a successful push, [Release](../.github/workflows/release.yml) checks that the tested revision is still current. Changes to the compiler, runtime, standard library, build inputs or packager qualify for a release. Documentation, tests and site edits alone leave a published version unchanged.

The release planner reads the current CMake version and its v-prefixed tag. For a published version it collects the intervening commits and advances the patch number by default. A conventional feat commit advances the minor number. An exclamation mark before the conventional commit separator or a BREAKING CHANGE footer advances the major number, or the minor number before 1.0. The workflow commits the version and CHANGELOG.md together. The built-in Actions token keeps that commit from starting another push cycle.

An explicitly prepared stable version with a matching changelog heading and no tag is built as written. The release jobs build Windows x64 and Linux x64 on the same commit, check each extracted installation, verify both digests, attest the files and publish their checksums and commit-based release notes. Use the Release workflow on main with the existing version to retry a failed build. Never move a published tag or replace a released archive.

## Websites

[Check and deploy Agni sites](../.github/workflows/web.yml) runs on changes to the language site, generated documentation inputs, registry or deployment workflow. Pull requests run checks only. On main, deployment requires the generated manual, type checks, both production builds, registry browser and Worker tests, and two Wrangler dry runs. The deploy job retrieves the checked assets and verifies the public documentation, package homepage and registry health endpoint.

Configure the repository Actions variable CLOUDFLARE_ACCOUNT_ID and secret CLOUDFLARE_API_TOKEN for the agni-site and agni-registry Workers with permission to upload and deploy versions. The workflow leaves existing custom domains and schedules in place. Database migrations and registry data changes are separate operations. A manual run of the website workflow on main repeats checks before deployment.

## Packages

The [package repository](https://github.com/willramanand/agni-packages) independently validates package manifests, dependencies, offline locks and archives against a pinned Agni revision. Its release tags use the packages-v prefix. When updating the compiler pin, run Validate Agni pair with the full Agni and package commit IDs to verify the combination.
