#!/usr/bin/env python3
"""Export all OpenCode sessions to individual Markdown files."""

import json
import os
import sqlite3
from datetime import datetime, timezone

DB_PATH = os.path.expanduser("~/.local/share/opencode/opencode.db")
OUTPUT_DIR = "opencode_sessions"


def fmt_ts(ms):
    return datetime.fromtimestamp(ms / 1000, tz=timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC")


def fmt_tokens(t):
    parts = []
    if t.get("input"):
        parts.append(f"in:{t['input']}")
    if t.get("output"):
        parts.append(f"out:{t['output']}")
    if t.get("reasoning"):
        parts.append(f"reason:{t['reasoning']}")
    if t.get("cache", {}).get("read"):
        parts.append(f"cache_r:{t['cache']['read']}")
    return " ".join(parts) if parts else "-"


def fmt_cost(c):
    if c is None or c == 0:
        return "$0"
    return f"${c:.6f}"


def render_part(pd):
    ptype = pd.get("type")
    if ptype == "text":
        return pd.get("text", "") + "\n"

    if ptype == "reasoning":
        text = pd.get("text", "")
        # Use HTML details tag for collapsible reasoning (GitHub-compatible)
        return f'<details>\n<summary>Thinking</summary>\n\n{text}\n\n</details>\n\n'

    if ptype == "tool":
        tool = pd.get("tool", "?")
        call_id = pd.get("callID", "")[:12]
        state = pd.get("state", {})
        status = state.get("status", "?")
        inp = state.get("input", {})
        out = state.get("output", "") or ""
        metadata = state.get("metadata", {})

        lines = []
        lines.append(f"**Tool: `{tool}`** (call: `{call_id}`, status: `{status}`)\n")

        if inp:
            lines.append("Input:")
            lines.append("```json")
            lines.append(json.dumps(inp, ensure_ascii=False, indent=2))
            lines.append("```\n")

        # For bash output, show content directly without wrapping in extra code block
        if tool == "bash" and out and out != "(no output)":
            lines.append("Output:")
            lines.append("```")
            lines.append(out.strip())
            lines.append("```\n")
        elif out and out != "(no output)":
            lines.append("Output:")
            lines.append("```")
            lines.append(out[:5000])
            if len(out) > 5000:
                lines.append("... (truncated)")
            lines.append("```\n")

        if metadata.get("exit") is not None:
            lines.append(f"Exit code: `{metadata['exit']}`\n")

        return "\n".join(lines) + "\n"

    if ptype == "step-start":
        return "---\n"
    if ptype == "step-finish":
        tokens = pd.get("tokens", {})
        cost = pd.get("cost")
        return f"\n> Tokens: {fmt_tokens(tokens)} | Cost: {fmt_cost(cost)}\n\n---\n\n"
    if ptype == "patch":
        files = pd.get("files", [])
        hsh = pd.get("hash", "")[:8]
        return f"\n> Patch `{hsh}`: {', '.join(files)}\n\n"

    return f"<!-- unknown part: {ptype} -->\n"


def export_all():
    conn = sqlite3.connect(DB_PATH)
    conn.row_factory = sqlite3.Row
    cur = conn.cursor()

    os.makedirs(OUTPUT_DIR, exist_ok=True)

    cur.execute("""
        SELECT id, slug, title, directory, time_created, time_updated,
               cost, tokens_input, tokens_output, tokens_reasoning,
               tokens_cache_read, tokens_cache_write, model, agent
        FROM session
        WHERE time_archived IS NULL
        ORDER BY time_created
    """)
    sessions = cur.fetchall()

    print(f"Found {len(sessions)} active sessions")

    for sess in sessions:
        sid = sess["id"]
        slug = sess["slug"]
        title = sess["title"] or slug
        directory = sess["directory"] or ""

        # Collect messages
        cur.execute("""
            SELECT id, data FROM message
            WHERE session_id = ?
            ORDER BY time_created
        """, (sid,))
        msgs = cur.fetchall()

        parts_by_msg = {}
        cur2 = conn.cursor()
        for m in msgs:
            cur2.execute("""
                SELECT data FROM part
                WHERE message_id = ?
                ORDER BY time_created
            """, (m["id"],))
            parts_by_msg[m["id"]] = [json.loads(r[0]) for r in cur2.fetchall()]

        # Build markdown
        lines = []
        lines.append(f"# {title}")
        lines.append("")
        lines.append(f"- **Session**: `{slug}` (`{sid}`)")
        lines.append(f"- **Directory**: `{directory}`")
        lines.append(f"- **Created**: {fmt_ts(sess['time_created'])}")
        lines.append(f"- **Updated**: {fmt_ts(sess['time_updated'])}")
        if sess["model"]:
            lines.append(f"- **Model**: `{sess['model']}`")
        if sess["agent"]:
            lines.append(f"- **Agent**: `{sess['agent']}`")

        total_cost = sess["cost"] or 0
        ti = sess["tokens_input"] or 0
        to = sess["tokens_output"] or 0
        tr = sess["tokens_reasoning"] or 0
        lines.append(f"- **Tokens**: input={ti} output={to} reasoning={tr}")
        lines.append(f"- **Cost**: ${total_cost:.6f}" if total_cost > 0 else "- **Cost**: $0")
        lines.append("")
        lines.append("---")
        lines.append("")

        # Render messages
        for m in msgs:
            md = json.loads(m[1])
            role = md.get("role", "?")

            if role == "user":
                lines.append(f"## User")
                for p in parts_by_msg[m["id"]]:
                    lines.append(render_part(p))
                lines.append("")

            elif role == "assistant":
                mode = md.get("mode", "")
                model = md.get("modelID", "") or md.get("model", "")
                provider = md.get("providerID", "")
                model_str = f"`{provider}/{model}`" if provider and model else ""

                header = "## Assistant"
                if mode:
                    header += f" (mode: `{mode}`)"
                if model_str:
                    header += f" [{model_str}]"
                lines.append(header)
                lines.append("")

                # Check if there's text output directly
                has_text_output = any(
                    p.get("type") == "text" for p in parts_by_msg[m["id"]]
                )

                for p in parts_by_msg[m["id"]]:
                    lines.append(render_part(p))

                lines.append("")

            else:
                lines.append(f"## {role}")
                lines.append("")

        # Write file
        safe_name = "".join(c if c.isalnum() or c in "-_" else "_" for c in slug)
        fpath = os.path.join(OUTPUT_DIR, f"{safe_name}.md")
        with open(fpath, "w") as f:
            f.write("\n".join(lines))
        print(f"  Exported: {fpath} ({len(msgs)} messages)")

    # Also write an index
    idx_lines = ["# OpenCode Session Exports\n", ""]
    idx_lines.append(f"Generated: {datetime.now(timezone.utc).strftime('%Y-%m-%d %H:%M:%S UTC')}\n\n")
    idx_lines.append("| Session | Title | Directory | Messages | Tokens | Cost |")
    idx_lines.append("|---------|-------|-----------|----------|--------|------|")
    for sess in sessions:
        safe_name = "".join(c if c.isalnum() or c in "-_" else "_" for c in sess["slug"])
        cur.execute("SELECT COUNT(*) FROM message WHERE session_id = ?", (sess["id"],))
        n_msgs = cur.fetchone()[0]
        ti = sess["tokens_input"] or 0
        to = sess["tokens_output"] or 0
        tc = sess["cost"] or 0
        idx_lines.append(
            f"| [{sess['slug']}]({safe_name}.md) | {sess['title'] or '-'} | "
            f"`{sess['directory']}` | {n_msgs} | in:{ti} out:{to} | ${tc:.4f} |"
        )

    with open(os.path.join(OUTPUT_DIR, "README.md"), "w") as f:
        f.write("\n".join(idx_lines) + "\n")
    print(f"\n  Index: {os.path.join(OUTPUT_DIR, 'README.md')}")

    conn.close()
    print(f"\nDone! Exported to '{OUTPUT_DIR}/'")


if __name__ == "__main__":
    export_all()
