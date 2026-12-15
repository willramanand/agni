//! Zed extension for Agni (formerly Crux).
//!
//! Syntax (highlighting, brackets, indentation, outline) comes from the tree-sitter grammar
//! declared in `extension.toml`. Language intelligence comes only from the project CLI's
//! language server, `agni lsp` (with legacy `crux lsp` fallback), which this extension starts
//! when `agni` or `crux` is on the worktree's PATH. The extension contains no language logic of its own.

use zed_extension_api::{self as zed, LanguageServerId, Result};

const PRIMARY_BINARY: &str = "agni";
const LEGACY_BINARY: &str = "crux";

struct CruxExtension;

impl zed::Extension for CruxExtension {
    fn new() -> Self {
        CruxExtension
    }

    fn language_server_command(
        &mut self,
        _language_server_id: &LanguageServerId,
        worktree: &zed::Worktree,
    ) -> Result<zed::Command> {
        let command = worktree
            .which(PRIMARY_BINARY)
            .or_else(|| worktree.which(LEGACY_BINARY))
            .ok_or_else(|| {
                format!(
                    "Agni language server unavailable: neither `{PRIMARY_BINARY}` nor `{LEGACY_BINARY}` was found on PATH. \
                     Install the Agni toolchain (which provides `{PRIMARY_BINARY} lsp`) and make sure \
                     it is on PATH for this worktree. Syntax highlighting works without it."
                )
            })?;
        Ok(zed::Command {
            command,
            args: vec!["lsp".to_string()],
            env: worktree.shell_env(),
        })
    }

    // Inlay hint switches (D221), from the user's Zed settings:
    // `"lsp": { "agni": { "settings": { "inlayHints": { "parameterNames": false } } } }`.
    // The server reads them nested under `agni` (with legacy `crux` fallback), at start and on every settings change.
    fn language_server_initialization_options(
        &mut self,
        language_server_id: &LanguageServerId,
        worktree: &zed::Worktree,
    ) -> Result<Option<zed::serde_json::Value>> {
        self.language_server_workspace_configuration(language_server_id, worktree)
    }

    fn language_server_workspace_configuration(
        &mut self,
        _language_server_id: &LanguageServerId,
        worktree: &zed::Worktree,
    ) -> Result<Option<zed::serde_json::Value>> {
        let settings = zed::settings::LspSettings::for_worktree("agni", worktree)
            .ok()
            .and_then(|lsp| lsp.settings)
            .or_else(|| {
                zed::settings::LspSettings::for_worktree(LEGACY_BINARY, worktree)
                    .ok()
                    .and_then(|lsp| lsp.settings)
            })
            .unwrap_or_else(|| zed::serde_json::json!({}));
        Ok(Some(zed::serde_json::json!({ "agni": settings })))
    }
}

zed::register_extension!(CruxExtension);
