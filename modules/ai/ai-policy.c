/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* ai-policy.c - keeping the assistant away from local files and commands */

#include "ai-policy.h"

#include <ai-glib.h>

/*
 * By default (modules.ai.allow_files: false) the assistant may neither
 * read nor write local files, and may not run commands (which can do
 * both). How that is enforced depends on the provider:
 *
 *   HTTP APIs (claude, openai, openai-compatible, gemini, grok, ollama):
 *       a model only gets the tools its caller passes; the module passes
 *       none, so there is nothing to restrict.
 *   claude-code, grok-build, opencode (agent CLIs with file tools):
 *       every file, command and network tool is denied with the CLI's own
 *       permission controls, nothing is auto-approved, and user MCP
 *       servers are not loaded where the CLI allows that.
 *   codex-cli, cursor, antigravity, claude-tmux:
 *       ai-glib can make these read-only at best; reading files cannot be
 *       switched off. The module refuses them (fails closed) unless the
 *       operator sets allow_files: true.
 *
 * Every agent CLI also runs in @workdir, a private empty directory, and
 * without resuming sessions, whatever allow_files says. With allow_files
 * the CLI keeps its own defaults, which never auto-approve: ai-glib leaves
 * skip-permissions off and so does this module.
 */

/* claude-code built-ins that touch files, run code or reach the network */
#define CLAUDE_CODE_DENY \
	"Bash,BashOutput,KillShell,Read,Write,Edit,MultiEdit,NotebookEdit,NotebookRead,Glob,Grep,LS," \
	"WebFetch,WebSearch,Task,Agent,Skill,SlashCommand"

/* grok-build tool names (wire names), denied besides --tools "" */
#define GROK_BUILD_DENY \
	"read_file,list_dir,search_replace,delete_file,edit_notebook,run_terminal_command," \
	"get_terminal_command_output,kill_terminal_command,spawn_subagent,send_subagent_message," \
	"search_tool,web_search,web_fetch"

/* opencode: deny every permission it knows, through its config override */
#define OPENCODE_DENY_CONFIG \
	"{\"permission\":{\"*\":\"deny\",\"read\":\"deny\",\"edit\":\"deny\",\"bash\":\"deny\"," \
	"\"webfetch\":\"deny\",\"websearch\":\"deny\",\"external_directory\":\"deny\"}}"

/**
 * lrs_ai_policy_apply:
 * @provider: a provider from ai_provider_factory_new()
 * @allow_files: modules.ai.allow_files
 * @workdir: an empty private directory agent CLIs run in
 * @error: return location for an error
 *
 * Applies the file and command policy above to @provider.
 *
 * Returns: %FALSE (with %LRS_ERROR_FORBIDDEN) when @provider cannot be kept
 *   away from local files and @allow_files is not set
 */
gboolean
lrs_ai_policy_apply(
	GObject      *provider,
	gboolean      allow_files,
	const gchar  *workdir,
	GError      **error
){
	AiCliClient *cli;

	g_return_val_if_fail(G_IS_OBJECT(provider), FALSE);

	/* HTTP API providers: no tools are ever passed, nothing to do */
	if (!AI_IS_CLI_CLIENT(provider))
		return TRUE;

	/* every agent CLI: a private empty working directory, no session
	 * reuse (the full history is sent each turn), never auto-approve */
	cli = AI_CLI_CLIENT(provider);
	ai_cli_client_set_working_directory(cli, workdir);
	ai_cli_client_set_session_persistence(cli, FALSE);
	g_object_set(provider, "skip-permissions", FALSE, NULL);
	if (allow_files)
		return TRUE;

	if (AI_IS_CLAUDE_CODE_CLIENT(provider)) {
		g_object_set(provider,
		             "disallowed-tools", CLAUDE_CODE_DENY,
		             "permission-mode", "dontAsk",
		             "strict-mcp-config", TRUE,
		             NULL);
		return TRUE;
	}
	if (AI_IS_GROK_BUILD_CLIENT(provider)) {
		g_object_set(provider,
		             "tools", "",
		             "disallowed-tools", GROK_BUILD_DENY,
		             "permission-mode", "dontAsk",
		             "disable-web-search", TRUE,
		             NULL);
		return TRUE;
	}
	if (AI_IS_OPENCODE_CLIENT(provider)) {
		ai_cli_client_set_env(cli, "OPENCODE_CONFIG_CONTENT", OPENCODE_DENY_CONFIG);
		ai_cli_client_unset_env(cli, "OPENCODE_PERMISSION");
		g_object_set(provider, "pure", TRUE, NULL);
		return TRUE;
	}

	/* codex-cli, cursor, antigravity, claude-tmux and anything newer */
	g_set_error(error, LRS_ERROR, LRS_ERROR_FORBIDDEN,
	            "the %s provider cannot be kept from reading local files; pick another provider "
	            "(modules.ai.provider) or set modules.ai.allow_files: true to use it anyway",
	            G_OBJECT_TYPE_NAME(provider));
	return FALSE;
}
