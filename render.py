#!/usr/bin/env python3
"""Render the pcio (ds41-fast v0.19.0) four-node TP4 ring4 target.

Pure projection: reads ``spark/config.yaml`` (business limits / endpoints) and
the site profile ``spark/pcio/config/tp4-ring.json``; never starts, stops or
reconfigures a host.  The startup wrapper writes the rendered cluster.conf and
sparknet node map to ``/opt/runtime_assets/pcio`` on the head.
"""
from __future__ import annotations

import argparse
import json
import math
import os
import re
import sys
from pathlib import Path

SPARK = Path(__file__).resolve().parents[1]
OWNER = Path(__file__).resolve().parent
PROFILE_PATH = OWNER / "config" / "tp4-ring.json"

sys.path.insert(0, str(SPARK))
from ring_networking_adapter import (  # noqa: E402
    load_ring_topology,
    physical_ring_order,
    sparknet_node_environment,
    sparknet_node_map,
    sparknet_profile,
    sparknet_transport,
)


class RecipeError(SystemExit):
    pass


def yaml_load(path: Path) -> dict:
    import yaml

    data = yaml.safe_load(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise RecipeError(f"configuration must be a mapping: {path}")
    return data


def write_atomic(path: Path, text: str) -> None:
    import tempfile

    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    fd, tmp = tempfile.mkstemp(prefix=".pcio-", dir=str(path.parent))
    try:
        os.fchmod(fd, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as stream:
            stream.write(text)
        os.replace(tmp, path)
    finally:
        if os.path.exists(tmp):
            os.unlink(tmp)


def _positive_int(engine: dict, key: str) -> int:
    raw = str(engine.get(key, "")).strip()
    if not raw.isdigit() or int(raw) < 1:
        raise RecipeError(f"engines.pcio.{key} must be a positive integer: {raw or '<empty>'}")
    return int(raw)


def _sha256_field(value: object, label: str) -> str:
    text = str(value or "").strip()
    if not re.fullmatch(r"sha256:[0-9a-f]{64}", text) or text == "sha256:" + "0" * 64:
        raise RecipeError(f"spark/config.yaml {label} is not locked: {text or '<empty>'}")
    return text


def _kv_valid_capacity(slots: int, tokens: int, max_len: int) -> bool:
    """Mirror include/ds41_kv_layout.hpp::kv_valid_capacity for gate checks."""
    if not (1 <= slots <= 64 and 1024 <= tokens <= 33554432 and 1024 <= max_len <= 1048576):
        return False
    sources = slots * 4
    entries = (5 * tokens + 1) // 2
    pages = (entries + 63) // 64 + sources
    per_slot_pages = (max_len + 63) // 64
    if pages <= 0 or pages > (2**31) // 64:
        return False
    return sources * per_slot_pages <= 2**31 - 1


def _parse_api_url(raw: str) -> tuple[str, int]:
    text = raw.strip()
    match = re.fullmatch(r"http://([^/:]+):([0-9]+)/v1/models", text)
    if not match:
        raise RecipeError(f"engines.pcio.api_url must be http://0.0.0.0:<port>/v1/models: {raw}")
    return match.group(1), int(match.group(2))


GGUF_NAME_RE = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]*\.gguf")


def _glp_projection(platform: dict, served: str) -> dict:
    """Validate the site GLP block and project it to cluster.conf settings.

    ``platform.glp.enabled: false`` (or an absent block) is the explicit stock
    opt-out: no DS41_GLP_* setting is rendered and no GLP kernel runs. When
    enabled, every field is locked fail-closed before a single line is written.
    """
    raw = platform.get("glp")
    if raw is None:
        return {"enabled": False}
    if not isinstance(raw, dict):
        raise RecipeError("pcio site profile platform.glp must be a mapping")
    enabled = raw.get("enabled", False)
    if not isinstance(enabled, bool):
        raise RecipeError("pcio site profile platform.glp.enabled must be true or false")
    if not enabled:
        return {"enabled": False}

    file_name = str(raw.get("file", "")).strip()
    if not GGUF_NAME_RE.fullmatch(file_name):
        raise RecipeError(
            "pcio site profile platform.glp.file must be a plain .gguf file name: "
            f"{file_name or '<empty>'}"
        )
    sha256 = _sha256_field(raw.get("sha256"), "pcio site profile platform.glp.sha256")
    alpha_raw = raw.get("alpha")
    if isinstance(alpha_raw, bool) or not isinstance(alpha_raw, (int, float)):
        raise RecipeError("pcio site profile platform.glp.alpha must be a number")
    alpha = float(alpha_raw)
    if not math.isfinite(alpha) or not 0.0 < alpha <= 8.0:
        raise RecipeError(
            f"pcio site profile platform.glp.alpha must be in (0.0, 8.0], got {alpha_raw!r}"
        )
    dual_model = raw.get("dual_model", True)
    if not isinstance(dual_model, bool):
        raise RecipeError("pcio site profile platform.glp.dual_model must be true or false")
    model_name = str(raw.get("model_name", "")).strip()
    if model_name and not dual_model:
        raise RecipeError("pcio site profile platform.glp.model_name requires dual_model: true")
    if dual_model:
        if not model_name:
            raise RecipeError("pcio site profile platform.glp.model_name is required with dual_model: true")
        if model_name.startswith("--") or any(ch.isspace() for ch in model_name):
            raise RecipeError(
                f"pcio site profile platform.glp.model_name is not a valid model id: {model_name!r}"
            )
        if model_name == served:
            raise RecipeError("pcio site profile platform.glp.model_name must differ from the stock model name")
    return {
        "enabled": True,
        "file": file_name,
        "path": f"{platform['runtime_assets']}/glp/{file_name}",
        "sha256": sha256,
        "alpha": alpha,
        "alpha_value": format(alpha, ".10g"),
        "dual_model": dual_model,
        "model_name": model_name if dual_model else "",
    }


def _glp_cluster_lines(glp: dict) -> list[str]:
    if not glp.get("enabled"):
        return []
    lines = [
        f"DS41_GLP_FILE={glp['path']}",
        f"DS41_GLP_ALPHA={glp['alpha_value']}",
    ]
    if glp["dual_model"]:
        lines += ["DS41_GLP_DUAL_MODEL=1", f"DS41_GLP_MODEL_NAME={glp['model_name']}"]
    return lines


def render_all(config_path: Path) -> tuple[list[dict], str, dict]:
    config = yaml_load(config_path)
    profile = yaml_load(PROFILE_PATH)
    common = config.get("common") or {}
    engines = config.get("engines") or {}
    engine = engines.get("pcio")
    if not isinstance(engine, dict):
        raise RecipeError("spark/config.yaml missing engines.pcio")
    platform = profile.get("platform") or {}
    if str(engine.get("engine_dir", "")) != "pcio" or str(engine.get("env_dir", "")) != "pcio":
        raise RecipeError("engines.pcio.engine_dir/env_dir must both be pcio")
    if str(engine.get("kind", "")) != "native":
        raise RecipeError("engines.pcio.kind must be native")
    if not engine.get("enabled", True):
        raise RecipeError("engines.pcio must be enabled to render")
    if str(engine.get("nnodes", "")) != "4" or str(engine.get("tensor_parallel_size", "")) != "4":
        raise RecipeError("engines.pcio must declare nnodes: 4 and tensor_parallel_size: 4")
    if engine.get("head_node") or engine.get("allow_head_node_override"):
        raise RecipeError("pcio uses the physical common.ring rank order (head spark-a); head override is not enabled")
    if str(engine.get("remote_head", "")).lower() != "true":
        raise RecipeError("engines.pcio.remote_head must be true")
    model_root = str(common.get("model_path", "")).rstrip("/")
    if model_root != "/opt/models":
        raise RecipeError("common.model_path must be /opt/models")
    assets_root = str(common.get("runtime_assets_root", "")).rstrip("/")
    if assets_root != "/opt/runtime_assets":
        raise RecipeError("common.runtime_assets_root must be /opt/runtime_assets")
    if str(platform.get("runtime_assets")) != f"{assets_root}/pcio":
        raise RecipeError("pcio site profile runtime_assets must be /opt/runtime_assets/pcio")
    model_id = "deepseek-ai/DeepSeek-V4.1-Flash-1214"
    models = engine.get("models") or []
    if len(models) != 1 or str(models[0].get("id", "")) != model_id or str(models[0].get("role", "")) != "target":
        raise RecipeError(f"engines.pcio.models must be exactly [{{id: {model_id}, role: target}}]")
    api_host, api_port = _parse_api_url(str(engine.get("api_url", "")))
    if api_host != "0.0.0.0" or api_port != int(platform.get("api_port", 0)):
        raise RecipeError(f"engines.pcio.api_url must use site port {platform.get('api_port')}")
    api_key = str(engine.get("api_key", "")).strip()
    if not api_key:
        raise RecipeError("engines.pcio.api_key is required")
    served = str(engine.get("served_model_name", "")).strip()
    if served != "deepseek-v4.1-flash":
        raise RecipeError("engines.pcio.served_model_name must be deepseek-v4.1-flash")
    master_port = int(engine.get("master_port", 0) or 0)
    if master_port != int(platform.get("management_port", 29610)):
        raise RecipeError(f"engines.pcio.master_port must be {platform.get('management_port', 29610)}")

    max_request = _positive_int(engine, "max_request")
    max_token = _positive_int(engine, "max_token")
    if not 1 <= max_request <= 64:
        raise RecipeError("engines.pcio.max_request must be 1..64")
    if not 1024 <= max_token <= 1048576:
        raise RecipeError("engines.pcio.max_token must be 1024..1048576 (pcio kMaxCtx=1048576)")
    has_max_tokens = "max_tokens" in engine and str(engine.get("max_tokens", "")).strip() != ""
    max_tokens = _positive_int(engine, "max_tokens") if has_max_tokens else 8192
    if max_tokens > max_token:
        raise RecipeError("engines.pcio.max_tokens must be <= max_token")
    kv_tokens = max_request * max_token
    if not _kv_valid_capacity(max_request, kv_tokens, max_token):
        raise RecipeError(
            f"derived DS41_KV_TOKENS={kv_tokens} fails pcio kv_valid_capacity"
            f" (slots={max_request}, max_model_len={max_token})"
        )
    if kv_tokens < max_token or kv_tokens > 33554432:
        raise RecipeError(f"derived DS41_KV_TOKENS out of pcio range: {kv_tokens}")

    if sparknet_transport(config) != str(platform.get("transport", "")):
        raise RecipeError("common.ring.transport does not match pcio site profile")
    if sparknet_profile(config) != str(platform.get("profile", "")):
        raise RecipeError("common.ring.profile does not match pcio site profile")
    topology = load_ring_topology(config_path)
    order = physical_ring_order(config)
    if order != ["spark-a", "spark-b", "spark-c", "spark-d"]:
        raise RecipeError(f"common.ring rank order must be spark-a..spark-d, got {order}")
    if str(platform.get("head_node")) != "spark-a":
        raise RecipeError("pcio site profile head_node must be spark-a")
    node_map = sparknet_node_map(config)
    for node in order:
        sparknet_node_environment(config_path, node)

    runtime_sha = engine.get("runtime_sha256") or {}
    if not isinstance(runtime_sha, dict):
        raise RecipeError("engines.pcio.runtime_sha256 must be a mapping")
    serve_sha = _sha256_field(runtime_sha.get("ds41-serve"), "engines.pcio.runtime_sha256.ds41-serve")
    lib_sha = _sha256_field(runtime_sha.get("libds41_fast.so"), "engines.pcio.runtime_sha256.libds41_fast.so")
    manifest_sha = _sha256_field(engine.get("pack_manifest_sha256"), "engines.pcio.pack_manifest_sha256")
    tokenizer_sha = _sha256_field(engine.get("tokenizer_sha256"), "engines.pcio.tokenizer_sha256")

    memory = platform.get("memory") or {}
    kv_policy = platform.get("kv_policy") or {}
    engine_env = platform.get("engine_env") or {}
    glp = _glp_projection(platform, served)
    engram_cache_mib = int(memory.get("engram_cache_mib", 8192))
    min_free_mib = int(memory.get("min_free_mib", 3072))
    preboot_compact = int(memory.get("preboot_compact", 0))
    verify_engram = int(memory.get("verify_engram", 1))
    if preboot_compact != 0:
        raise RecipeError("pcio site profile must keep memory.preboot_compact=0 on shared hosts")
    if not kv_policy.get("vmm", True):
        raise RecipeError("pcio site profile must keep kv_policy.vmm=true for on-demand KV slabs")

    rank_order = [str(topology[n]["rank"]) for n in order]
    if rank_order != ["0", "1", "2", "3"]:
        raise RecipeError(f"common.ring ranks must be 0..3, got {rank_order}")

    hosts_array = " ".join(f"{common.get('user', 'chan')}@{topology[n]['management_ip']}" for n in order)
    control_plane = str(platform.get("control_plane", "wired")).strip()
    if control_plane == "wired":
        # DS41_HOSTS stays on the management LAN (SSH); DS41_PEERS uses the
        # physical 200G ring's primary (ports[0]) address in rank order, as
        # required for the published ring4 latency. The host route plan is
        # derived from common.ring by the fleet ring tooling.
        peer_ips = [topology[n]["fabric_ip0"].split("/", 1)[0] for n in order]
    elif control_plane == "management":
        peer_ips = [topology[n]["management_ip"] for n in order]
    else:
        raise RecipeError(f"unsupported platform.control_plane: {control_plane}")
    peers = ",".join(f"{ip}:{int(platform['management_port'])}" for ip in peer_ips)
    env_tokens = [f"DS41_SPARKNET_MAP={platform['ring_map']}"]
    for key in (
        "SPARKNET_ROCE_PROXY_CPU",
        "SPARKNET_ROCE_QP_TIMEOUT",
        "DS41_SPEC_K",
        "DS41_DRIVER_BURST_CAP_US",
        "DS41_RING_DIRECT",
        "DS41_RING_ZERO_COPY",
        "DS41_RING_PREFILL_AG",
        "DS41_RING_PREFILL_RS",
        "DS41_PAGE_KINDS",
    ):
        if str(engine_env.get(key, "")).strip():
            env_tokens.append(f"{key}={str(engine_env[key]).strip()}")
    env_tokens.extend(
        [
            f"DS41_ENGRAM_CACHE_MIB={engram_cache_mib}",
            f"DS41_ENGRAM_SAFETY_FLOOR_MIB={int(memory.get('engram_safety_floor_mib', 4096))}",
            f"DS41_KV_VMM={1 if kv_policy.get('vmm', True) else 0}",
            f"DS41_KV_VMM_SLAB_PAGES={int(kv_policy.get('vmm_slab_pages', 2048))}",
            f"DS41_KV_VMM_INIT_SLABS={int(kv_policy.get('vmm_init_slabs', 8))}",
            f"DS41_KV_VMM_MIN_SLABS={int(kv_policy.get('vmm_min_slabs', 16))}",
            f"DS41_KV_VMM_HEADROOM_SLABS={int(kv_policy.get('vmm_headroom_slabs', 2))}",
            f"DS41_KV_VMM_PRESSURE_MARGIN_MIB={int(kv_policy.get('vmm_pressure_margin_mib', 1024))}",
            f"DS41_KV_VMM_ENGRAM_RESERVE_MIB={int(kv_policy.get('vmm_engram_reserve_mib', 4096))}",
        ]
    )
    if has_max_tokens:
        env_tokens.append(f"DS41_MAX_TOKENS={max_tokens}")
    env_tokens.append("DS41_RING4_SPARSE_SWA=1") if False else None
    env_tokens = [t for t in env_tokens if t]

    cluster_conf = "\n".join(
        [
            "# Generated by spark/pcio/render.py from spark/config.yaml + site profile; do not edit.",
            f"DS41_HOSTS=({hosts_array})",
            f"DS41_PEERS={peers}",
            "DS41_VERBS=rocep1s0f0:3,roceP2p1s0f0:3",
            f"DS41_PORT={int(platform['inner_port'])}",
            f"DS41_MAX_SLOTS={max_request}",
            f"DS41_KV_TOKENS={kv_tokens}",
            f"DS41_MAX_MODEL_LEN={max_token}",
            f"DS41_ENGRAM_SAFETY_FLOOR_MIB={int(memory.get('engram_safety_floor_mib', 4096))}",
            f"DS41_MIN_FREE_MIB={min_free_mib}",
            f"DS41_PREBOOT_COMPACT={preboot_compact}",
            f"DS41_VERIFY_ENGRAM={verify_engram}",
            f"DS41_SERVE_BIN={platform['bin_dir']}/ds41-serve",
            f"DS41_LIB={platform['bin_dir']}/libds41_fast.so",
            f"DS41_PACK_DIR={platform['pack_dir']}",
            f"DS41_PACK_MANIFEST={platform['pack_dir']}/pack_manifest.json",
            f"DS41_TOKENIZER={platform['pack_dir']}/tokenizer.json",
            f"DS41_RUN_DIR={platform['run_dir']}",
            "DS41_ENV=(" + " ".join(env_tokens) + ")",
            f"DS41_EXTRA_ARGS=(--model-name {served})",
            *_glp_cluster_lines(glp),
            "",
        ]
    )
    units = []
    for rank, node in enumerate(order):
        record = topology[node]
        public_glp = {k: v for k, v in glp.items() if k != "alpha_value"}
        units.append(
            {
                "schema_version": 1,
                "name": f"pcio-r{rank}",
                "node": node,
                "rank": rank,
                "ssh": f"{common.get('user', 'chan')}@{record['management_ip']}",
                "management_ip": record["management_ip"],
                "api": {
                    "url": f"http://0.0.0.0:{api_port}/v1/models",
                    "port": api_port,
                    "inner_port": int(platform["inner_port"]),
                    "api_key": api_key,
                    "served_model_name": served,
                    "glp": public_glp,
                },
                "sizing": {
                    "max_request": max_request,
                    "max_token": max_token,
                    "max_tokens": max_tokens,
                    "max_tokens_env": has_max_tokens,
                    "kv_tokens": kv_tokens,
                    "kv_vmm": bool(kv_policy.get("vmm", True)),
                    "engram_cache_mib": engram_cache_mib,
                    "engine_floor_mib": min_free_mib,
                    "source": "DS41_KV_TOKENS = max_request * max_token (on-demand VMM slabs)",
                },
                "runtime": {
                    "kind": "native",
                    "bin_dir": platform["bin_dir"],
                    "pack_dir": platform["pack_dir"],
                    "ring_map": platform["ring_map"],
                    "run_dir": platform["run_dir"],
                    "serve_sha256": serve_sha,
                    "lib_sha256": lib_sha,
                    "pack_manifest_sha256": manifest_sha,
                    "tokenizer_sha256": tokenizer_sha,
                    "transport": platform["transport"],
                    "profile": platform["profile"],
                },
                "env": {
                    "DS41_HOSTS": f"{common.get('user', 'chan')}@{record['management_ip']}",
                    "DS41_PEERS": peers,
                    "DS41_MAX_SLOTS": str(max_request),
                    "DS41_KV_TOKENS": str(kv_tokens),
                    "DS41_MAX_MODEL_LEN": str(max_token),
                    "DS41_MAX_TOKENS": str(max_tokens) if has_max_tokens else "",
                    "DS41_SPARKNET_MAP": platform["ring_map"],
                    "DS41_PREBOOT_COMPACT": str(preboot_compact),
                    "DS41_VERIFY_ENGRAM": str(verify_engram),
                    "DS41_GLP_FILE": glp.get("path", ""),
                    "DS41_GLP_ALPHA": glp.get("alpha_value", ""),
                    "DS41_GLP_DUAL_MODEL": "1" if glp.get("dual_model") else "",
                    "DS41_GLP_MODEL_NAME": glp.get("model_name", ""),
                },
            }
        )
    return units, cluster_conf, node_map


def gate(config_path: Path) -> list[str]:
    issues: list[str] = []
    try:
        render_all(config_path)
    except (RecipeError, OSError, ValueError, KeyError, TypeError) as error:
        issues.append(str(error))
    return issues


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--config", type=Path, required=True)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--mode", choices=["gate", "render"], default="gate")
    args = parser.parse_args()
    try:
        issues = gate(args.config)
        if issues:
            raise RecipeError("; ".join(issues))
        units, cluster_conf, node_map = render_all(args.config)
        if args.mode == "render":
            if args.output is None:
                raise RecipeError("--output is required for render mode")
            for unit in units:
                write_atomic(
                    args.output / (unit["name"] + ".json"),
                    json.dumps(unit, indent=2, sort_keys=True) + "\n",
                )
            write_atomic(args.output / "cluster.conf", cluster_conf)
            write_atomic(
                args.output / "nodes-ring4.local.json",
                json.dumps(node_map, indent=2, sort_keys=True) + "\n",
            )
        print(
            json.dumps(
                {
                    "target": "pcio",
                    "ranks": len(units),
                    "head": units[0]["node"],
                    "api": units[0]["api"]["url"],
                    "served_model_name": units[0]["api"]["served_model_name"],
                    "glp_enabled": units[0]["api"]["glp"]["enabled"],
                    "glp_model_name": units[0]["api"]["glp"].get("model_name", ""),
                    "glp_alpha": units[0]["api"]["glp"].get("alpha"),
                    "max_request": units[0]["sizing"]["max_request"],
                    "max_token": units[0]["sizing"]["max_token"],
                    "kv_tokens": units[0]["sizing"]["kv_tokens"],
                    "mode": args.mode,
                },
                sort_keys=True,
            )
        )
        return 0
    except (RecipeError, OSError, ValueError, KeyError, TypeError) as error:
        print(f"pcio render: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
