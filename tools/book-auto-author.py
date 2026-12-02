#!/usr/bin/env python3
"""Optional LLM-assisted Book prose and example updater for releases.

Reads the compiler/std drift brief from tools/book-drift.py and the current Book
chapters, requests targeted chapter/guide updates from an LLM API (Anthropic,
Gemini or OpenAI via stdlib urllib — no third-party packages), applies edits
strictly inside docs/book/ and docs/guide/, runs tools/sync-book.py and
tests/book.py to verify every sample compiles and runs, retries once on any
compiler/test error, and rolls back cleanly if verification still fails.

When no drift is detected or no API key is set (unless --require-key), exits 0
after printing status so CI workflows degrade gracefully.
"""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import urllib.error
import urllib.request

sys.path.insert(0, str(Path(__file__).resolve().parent))
import book_surface as bs  # noqa: E402

ROOT = bs.ROOT
ALLOWED_PREFIXES = ('docs/book/chapters/', 'docs/book/README.md', 'docs/guide/')
FORBIDDEN_FILES = {'docs/guide/std-index.md', 'docs/book/reference.md', 'docs/book/outputs.json', 'docs/book/surface.json'}


def detect_provider(requested=None):
    if requested:
        return requested
    if os.environ.get('ANTHROPIC_API_KEY'):
        return 'anthropic'
    if os.environ.get('GEMINI_API_KEY'):
        return 'gemini'
    if os.environ.get('OPENAI_API_KEY'):
        return 'openai'
    return None


def call_llm(provider, model, system_prompt, user_prompt):
    if provider == 'anthropic':
        key = os.environ['ANTHROPIC_API_KEY']
        model = model or os.environ.get('BOOK_AUTO_MODEL', 'claude-sonnet-4-20250514')
        payload = {
            'model': model,
            'max_tokens': 16384,
            'system': system_prompt,
            'messages': [{'role': 'user', 'content': user_prompt}],
        }
        req = urllib.request.Request(
            'https://api.anthropic.com/v1/messages',
            data=json.dumps(payload).encode(),
            headers={
                'content-type': 'application/json',
                'x-api-key': key,
                'anthropic-version': '2023-06-01',
            },
        )
        with urllib.request.urlopen(req, timeout=240) as resp:
            data = json.loads(resp.read().decode())
        return ''.join(part.get('text', '') for part in data.get('content', []) if part.get('type') == 'text')

    if provider == 'gemini':
        key = os.environ['GEMINI_API_KEY']
        model = model or os.environ.get('BOOK_AUTO_MODEL', 'gemini-2.5-pro')
        url = f'https://generativelanguage.googleapis.com/v1beta/models/{model}:generateContent?key={key}'
        payload = {
            'system_instruction': {'parts': [{'text': system_prompt}]},
            'contents': [{'role': 'user', 'parts': [{'text': user_prompt}]}],
            'generationConfig': {'responseMimeType': 'application/json'},
        }
        req = urllib.request.Request(
            url,
            data=json.dumps(payload).encode(),
            headers={'content-type': 'application/json'},
        )
        with urllib.request.urlopen(req, timeout=240) as resp:
            data = json.loads(resp.read().decode())
        candidates = data.get('candidates', [])
        if not candidates:
            raise RuntimeError(f'Gemini returned no candidates: {data}')
        return ''.join(part.get('text', '') for part in candidates[0].get('content', {}).get('parts', []))

    if provider == 'openai':
        key = os.environ['OPENAI_API_KEY']
        model = model or os.environ.get('BOOK_AUTO_MODEL', 'gpt-4.1')
        payload = {
            'model': model,
            'response_format': {'type': 'json_object'},
            'messages': [
                {'role': 'system', 'content': system_prompt},
                {'role': 'user', 'content': user_prompt},
            ],
        }
        req = urllib.request.Request(
            'https://api.openai.com/v1/chat/completions',
            data=json.dumps(payload).encode(),
            headers={
                'content-type': 'application/json',
                'authorization': f'Bearer {key}',
            },
        )
        with urllib.request.urlopen(req, timeout=240) as resp:
            data = json.loads(resp.read().decode())
        return data['choices'][0]['message']['content']

    raise ValueError(f'unknown provider: {provider}')


def parse_json_response(text):
    text = text.strip()
    fence = re.search(r'```(?:json)?\s*\n(.*?)\n```', text, re.S)
    if fence:
        text = fence.group(1).strip()
    return json.loads(text)


def is_allowed_path(rel):
    if '..' in Path(rel).parts or Path(rel).is_absolute():
        return False
    if rel in FORBIDDEN_FILES:
        return False
    return any(rel == p or rel.startswith(p) for p in ALLOWED_PREFIXES)


def build_context(drift_prompt):
    parts = [drift_prompt, '\n## Current Book files\n']
    for path in [ROOT / 'docs/book/README.md'] + sorted((ROOT / 'docs/book/chapters').glob('*.txt')):
        rel = path.relative_to(ROOT).as_posix()
        parts.append(f'### {rel}\n```text\n{path.read_text()}\n```\n')
    return '\n'.join(parts)


def run_step(args, env):
    return subprocess.run(args, cwd=ROOT, capture_output=True, text=True, timeout=300, env=env)


def main():
    parser = argparse.ArgumentParser(description='Update Book prose/examples via LLM when drift exists.')
    parser.add_argument('--provider', choices=('anthropic', 'gemini', 'openai'))
    parser.add_argument('--model', default=None)
    parser.add_argument('--require-key', action='store_true', help='Fail if no API key is configured')
    parser.add_argument('--max-attempts', type=int, default=2)
    args = parser.parse_args()

    dyn_bin = bs.find_compiler(ROOT)
    env = bs.dyn_env(ROOT)
    env['DYN'] = dyn_bin

    drift_res = run_step([sys.executable, str(ROOT / 'tools/book-drift.py'), '--json'], env)
    if drift_res.returncode != 0:
        raise SystemExit(drift_res.stderr or drift_res.stdout)
    report = json.loads(drift_res.stdout)
    if not report.get('has_drift'):
        print('book-auto-author: no drift detected; nothing to update')
        return

    provider = detect_provider(args.provider)
    if not provider:
        msg = (
            'book-auto-author: drift detected, but no ANTHROPIC_API_KEY, GEMINI_API_KEY or '
            'OPENAI_API_KEY is set. Run `python3 tools/book-drift.py --prompt` to update manually.'
        )
        print(msg)
        if args.require_key:
            raise SystemExit(1)
        return

    prompt_res = run_step([sys.executable, str(ROOT / 'tools/book-drift.py'), '--prompt'], env)
    if prompt_res.returncode != 0:
        raise SystemExit(prompt_res.stderr or prompt_res.stdout)

    system_prompt = (
        'You maintain The Dyn Book. Return ONLY valid JSON with shape:\n'
        '{"summary": "short bullet summary", "edits": [{"path": "docs/book/chapters/...", "content": "full file text"}]}\n'
        'Rules:\n'
        '- Edit ONLY files under docs/book/chapters/, docs/book/README.md, or docs/guide/ (never std-index.md or reference.md).\n'
        '- Every ```dyn block in docs/book/chapters/*.txt MUST be a complete, self-contained main.dyn that compiles and runs.\n'
        '- Keep edits minimal, accurate and idiomatic to Dyn; update only files needed for the reported drift.\n'
        '- If you add a new chapter, also update docs/book/README.md and docs/book/chapters/01-start.txt (nav.txt is not editable here, so prefer updating existing chapters unless necessary).\n'
    )

    user_prompt = build_context(prompt_res.stdout)
    backups = {}
    created = []

    def restore():
        for rel, content in backups.items():
            (ROOT / rel).write_text(content)
        for rel in created:
            target = ROOT / rel
            if target.exists():
                target.unlink()
        backups.clear()
        created.clear()

    last_error = ''
    for attempt in range(1, args.max_attempts + 1):
        prompt = user_prompt
        if last_error:
            prompt += f'\n## Previous attempt failed verification\nFix these errors and return the corrected full JSON:\n```text\n{last_error}\n```\n'
        print(f'book-auto-author: calling {provider} (attempt {attempt}/{args.max_attempts})...')
        raw = call_llm(provider, args.model, system_prompt, prompt)
        response = parse_json_response(raw)
        edits = response.get('edits', [])
        if not edits:
            print('book-auto-author: model proposed no file edits')
            return

        restore()
        # Also back up generated files that sync-book / book-drift touch.
        for extra in ('docs/book/outputs.json', 'docs/book/reference.md', 'docs/book/surface.json'):
            p = ROOT / extra
            if p.is_file():
                backups[extra] = p.read_text()

        for edit in edits:
            rel = edit['path']
            if not is_allowed_path(rel):
                restore()
                raise SystemExit(f'book-auto-author: disallowed edit path {rel!r}')
            target = ROOT / rel
            if target.is_file():
                backups.setdefault(rel, target.read_text())
            else:
                created.append(rel)
            target.write_text(edit['content'].rstrip('\n') + '\n')

        sync_res = run_step([sys.executable, str(ROOT / 'tools/sync-book.py'), '--no-examples'], env)
        if sync_res.returncode != 0:
            last_error = (sync_res.stdout + '\n' + sync_res.stderr)[-4000:]
            continue
        upd_res = run_step([sys.executable, str(ROOT / 'tools/book-drift.py'), '--update'], env)
        if upd_res.returncode != 0:
            last_error = (upd_res.stdout + '\n' + upd_res.stderr)[-4000:]
            continue
        test_res = run_step([sys.executable, str(ROOT / 'tests/book.py')], env)
        if test_res.returncode == 0:
            print('book-auto-author: PASS -', response.get('summary', 'Book updated and verified'))
            return
        last_error = (test_res.stdout + '\n' + test_res.stderr)[-4000:]

    restore()
    raise SystemExit(f'book-auto-author: verification failed after {args.max_attempts} attempts; rolled back.\n{last_error}')


if __name__ == '__main__':
    main()
