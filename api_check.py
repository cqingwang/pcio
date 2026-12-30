#!/usr/bin/env python3
"""Authenticated API smoke test for the pcio target (stdlib only)."""
from __future__ import annotations

import argparse
import json
import sys
import urllib.error
import urllib.request


def _request(url: str, *, method: str = "GET", headers: dict | None = None, body: dict | None = None):
    data = json.dumps(body).encode("utf-8") if body is not None else None
    request = urllib.request.Request(url, data=data, method=method, headers=headers or {})
    if data is not None:
        request.add_header("Content-Type", "application/json")
    try:
        with urllib.request.urlopen(request, timeout=120) as response:
            raw = response.read()
            return response.status, raw
    except urllib.error.HTTPError as error:
        return error.code, error.read()


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--base-url", default="http://127.0.0.1:8888")
    parser.add_argument("--api-key", required=True)
    parser.add_argument("--model", required=True)
    parser.add_argument("--glp-model", default="")
    parser.add_argument(
        "--extra-model",
        action="append",
        default=[],
        help="additional model id to smoke test (repeatable)",
    )
    args = parser.parse_args(argv)
    base = args.base_url.rstrip("/")
    auth = {"Authorization": f"Bearer {args.api_key}"}

    status, _ = _request(f"{base}/health")
    if status != 200:
        raise SystemExit(f"/health expected 200, got {status}")
    status, _ = _request(f"{base}/v1/models")
    if status != 401:
        raise SystemExit(f"/v1/models without key expected 401, got {status}")
    status, _ = _request(f"{base}/v1/models", headers={"Authorization": "Bearer wrong"})
    if status != 401:
        raise SystemExit(f"/v1/models with wrong key expected 401, got {status}")
    status, raw = _request(f"{base}/v1/models", headers=auth)
    if status != 200:
        raise SystemExit(f"/v1/models expected 200, got {status}")
    models = [item.get("id") for item in json.loads(raw).get("data", [])]
    if args.model not in models:
        raise SystemExit(f"/v1/models missing {args.model}: {models}")
    smoke_models = [args.model]
    if args.glp_model:
        if args.glp_model not in models:
            raise SystemExit(f"/v1/models missing GLP model {args.glp_model}: {models}")
        smoke_models.append(args.glp_model)
    extra_models = [m for m in args.extra_model if m and m not in smoke_models]
    for model in extra_models:
        if model not in models:
            raise SystemExit(f"/v1/models missing extra model {model}: {models}")
        smoke_models.append(model)
    reply_lens: dict[str, int] = {}
    for model in smoke_models:
        body = {
            "model": model,
            "messages": [{"role": "user", "content": "Reply with OK only."}],
            "max_tokens": 16,
            "temperature": 0,
        }
        status, raw = _request(f"{base}/v1/chat/completions", method="POST", headers=auth, body=body)
        if status != 200:
            raise SystemExit(f"/v1/chat/completions ({model}) expected 200, got {status}: {raw[:300]!r}")
        payload = json.loads(raw)
        choices = payload.get("choices") or []
        if not choices:
            raise SystemExit(f"chat completion ({model}) returned no choices")
        message = choices[0].get("message") or {}
        text = (message.get("content") or message.get("reasoning_content") or "").strip()
        if not text:
            raise SystemExit(f"chat completion ({model}) returned empty content")
        reply_lens[model] = len(text)
    result = {
        "ok": True,
        "model": args.model,
        "models": models,
        "reply_len": reply_lens[args.model],
    }
    if args.glp_model:
        result["glp_model"] = args.glp_model
        result["glp_reply_len"] = reply_lens[args.glp_model]
    if extra_models:
        result["extra_models"] = {model: reply_lens[model] for model in extra_models}
    print(json.dumps(result))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
