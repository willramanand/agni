//! Agni language support for Zed.
//!
//! The tree-sitter grammar handles syntax. The worktree's Agni executable
//! provides language intelligence over stdio.

use zed_extension_api::{self as zed, LanguageServerId, Result};

struct AgniExtension;

impl zed::Extension for AgniExtension {
    fn new() -> Self {
        AgniExtension
    }

    fn language_server_command(
        &mut self,
        _language_server_id: &LanguageServerId,
        worktree: &zed::Worktree,
    ) -> Result<zed::Command> {
        let command = worktree.which("agni").ok_or_else(|| {
            "Agni language server unavailable. Install Agni and add `agni` to this worktree's PATH. \
             Syntax highlighting works without it."
                .to_string()
        })?;
        Ok(zed::Command {
            command,
            args: vec!["lsp".to_string()],
            env: worktree.shell_env(),
        })
    }

    // Inlay hint switches (D221), from the user's Zed settings:
    // `"lsp": { "agni": { "settings": { "inlayHints": { "parameterNames": false } } } }`.
    // The server reads them nested under `agni`, at start and on every settings change.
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
            .unwrap_or_else(|| zed::serde_json::json!({}));
        Ok(Some(zed::serde_json::json!({ "agni": settings })))
    }
}

zed::register_extension!(AgniExtension);
