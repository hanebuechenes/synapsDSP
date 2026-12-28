from __future__ import annotations

import json
import os
import tempfile
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Callable

from fastapi import APIRouter, HTTPException
from pydantic import BaseModel, Field

router = APIRouter(prefix="/api/styles", tags=["styles"])

STYLES_DIR = Path(os.environ.get("SYNAPS_STYLES_DIR", "/opt/synapsDSP/config/styles"))
STYLES_FILE = STYLES_DIR / "styles.json"
QUARANTINE_FILE = STYLES_DIR / "quarantine.json"

_CONTRACTS_PROVIDER: Callable[[], list[dict[str, Any]]] | None = None
_PROMOTED_PROVIDER: Callable[[], list[dict[str, Any]]] | None = None


def configure_style_providers(
    contracts_provider: Callable[[], list[dict[str, Any]]] | None = None,
    promoted_provider: Callable[[], list[dict[str, Any]]] | None = None,
) -> None:
    global _CONTRACTS_PROVIDER, _PROMOTED_PROVIDER
    _CONTRACTS_PROVIDER = contracts_provider
    _PROMOTED_PROVIDER = promoted_provider


class StyleUpdate(BaseModel):
    label: str | None = None
    roles: list[str] | None = None
    weight: float | None = Field(default=None, ge=0.0, le=10.0)
    params: dict[str, Any] | None = None
    notes: str | None = None


class ReorderRequest(BaseModel):
    ordered_ids: list[str]


class QuarantineRequest(BaseModel):
    quarantined: bool
    reason: str = Field(default="", max_length=300)


class DryRunRequest(BaseModel):
    seed: int = 42
    module_limit: int = Field(default=40, ge=1, le=500)


def _atomic_write_json(path: Path, payload: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=".tmp_", dir=str(path.parent))
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            json.dump(payload, fh, indent=2, ensure_ascii=False)
            fh.write("\n")
        os.replace(tmp_name, path)
    finally:
        if os.path.exists(tmp_name):
            os.unlink(tmp_name)


def _load_styles() -> list[dict[str, Any]]:
    if not STYLES_FILE.is_file():
        return []
    data = json.loads(STYLES_FILE.read_text(encoding="utf-8"))
    rows = data.get("styles", []) if isinstance(data, dict) else data
    return sorted(rows, key=lambda s: s.get("rank", 9999))


def _load_quarantine() -> dict[str, dict[str, Any]]:
    if not QUARANTINE_FILE.is_file():
        return {}
    data = json.loads(QUARANTINE_FILE.read_text(encoding="utf-8"))
    return data if isinstance(data, dict) else {}


def _normalize_roles(raw_roles: Any) -> set[str]:
    if isinstance(raw_roles, list):
        return {str(r).strip().lower() for r in raw_roles if str(r).strip()}
    if isinstance(raw_roles, str):
        cleaned = raw_roles.strip().strip("{}")
        return {r.strip().strip('"').lower() for r in cleaned.split(",") if r.strip()}
    return set()


@router.get("")
def list_styles(include_quarantined: bool = True) -> dict[str, Any]:
    styles = _load_styles()
    qmap = _load_quarantine()
    out = []
    for s in styles:
        sid = s["id"]
        q = qmap.get(sid)
        item = {**s, "quarantined": bool(q), "quarantine": q}
        if include_quarantined or not item["quarantined"]:
            out.append(item)
    return {
        "styles": out,
        "count": len(out),
        "quarantine_count": len(qmap),
        "updated_at": datetime.now(timezone.utc).isoformat(),
    }


@router.put("/{style_id}")
def update_style(style_id: str, body: StyleUpdate) -> dict[str, Any]:
    styles = _load_styles()
    target = next((s for s in styles if s["id"] == style_id), None)
    if not target:
        raise HTTPException(status_code=404, detail="Unknown style_id")
    for field, val in body.model_dump(exclude_none=True).items():
        target[field] = val
    target["updated_at"] = datetime.now(timezone.utc).isoformat()
    _atomic_write_json(STYLES_FILE, {"styles": styles})
    return {"ok": True, "style": target}


@router.post("/reorder")
def reorder_styles(body: ReorderRequest) -> dict[str, Any]:
    styles = _load_styles()
    by_id = {s["id"]: s for s in styles}
    missing = [sid for sid in body.ordered_ids if sid not in by_id]
    if missing:
        raise HTTPException(status_code=400, detail=f"Unknown style ids: {missing}")
    rank = 1
    ordered = []
    seen = set()
    for sid in body.ordered_ids:
        if sid in seen:
            continue
        seen.add(sid)
        item = by_id[sid]
        item["rank"] = rank
        rank += 1
        ordered.append(item)
    for s in styles:
        if s["id"] not in seen:
            s["rank"] = rank
            rank += 1
            ordered.append(s)
    _atomic_write_json(STYLES_FILE, {"styles": ordered})
    return {"ok": True, "count": len(ordered)}


@router.post("/{style_id}/quarantine")
def set_quarantine(style_id: str, body: QuarantineRequest) -> dict[str, Any]:
    styles = _load_styles()
    if not any(s["id"] == style_id for s in styles):
        raise HTTPException(status_code=404, detail="Unknown style_id")
    qmap = _load_quarantine()
    if body.quarantined:
        qmap[style_id] = {
            "reason": body.reason.strip() or "manual quarantine",
            "at": datetime.now(timezone.utc).isoformat(),
        }
    else:
        qmap.pop(style_id, None)
    _atomic_write_json(QUARANTINE_FILE, qmap)
    return {"ok": True, "style_id": style_id, "quarantined": body.quarantined}


@router.post("/{style_id}/dry-run")
def dry_run_style(style_id: str, body: DryRunRequest) -> dict[str, Any]:
    styles = _load_styles()
    style = next((s for s in styles if s["id"] == style_id), None)
    if not style:
        raise HTTPException(status_code=404, detail="Unknown style_id")

    target_roles = _normalize_roles(style.get("roles", []))
    qmap = _load_quarantine()
    quarantined = style_id in qmap

    contracts: list[dict[str, Any]] = []
    if _CONTRACTS_PROVIDER is not None:
        try:
            contracts = _CONTRACTS_PROVIDER()
        except Exception as exc:
            contracts = [{"_error": str(exc)}]

    promoted: list[dict[str, Any]] = []
    if _PROMOTED_PROVIDER is not None:
        try:
            promoted = _PROMOTED_PROVIDER()
        except Exception:
            promoted = []

    promoted_by_mod: dict[str, list[dict[str, Any]]] = {}
    for p in promoted:
        mk = str(p.get("module_key") or "")
        if mk:
            promoted_by_mod.setdefault(mk, []).append(p)

    matched_active: list[str] = []
    matched_inactive: list[str] = []
    fx_fallback_modules: list[str] = []
    no_preset_modules: list[str] = []

    for c in contracts:
        if "_error" in c:
            continue
        mk = str(c.get("module_key") or "")
        croles = _normalize_roles(c.get("roles"))
        if target_roles and not (target_roles & croles):
            continue
        is_active = bool(c.get("is_active", True))
        if is_active:
            matched_active.append(mk)
            plist = promoted_by_mod.get(mk, [])
            if not plist:
                no_preset_modules.append(mk)
            elif all(str(x.get("kernel_build_tag") or "") == "fx_chain" for x in plist):
                fx_fallback_modules.append(mk)
        else:
            matched_inactive.append(mk)

    warnings: list[str] = []
    if quarantined:
        warnings.append(f"Style is currently quarantined ({qmap[style_id].get('reason', '')}).")
    if not matched_active:
        warnings.append("No active dsp_contracts matched target roles.")
    if matched_inactive:
        warnings.append(f"{len(matched_inactive)} inactive contracts match these roles.")
    if fx_fallback_modules:
        warnings.append(f"{len(fx_fallback_modules)} modules only resolve via fx_chains fallback.")

    sample_presets = []
    for mk in sorted(matched_active)[: body.module_limit]:
        plist = promoted_by_mod.get(mk, [])
        if plist:
            sample_presets.append(plist[0])

    return {
        "ok": True,
        "style_id": style_id,
        "seed": body.seed,
        "quarantined": quarantined,
        "target_roles": sorted(target_roles),
        "matched_active_count": len(matched_active),
        "matched_inactive_count": len(matched_inactive),
        "no_preset_active_count": len(no_preset_modules),
        "fx_fallback_count": len(fx_fallback_modules),
        "matched_active_modules": sorted(matched_active)[: body.module_limit],
        "matched_inactive_modules": sorted(matched_inactive)[: body.module_limit],
        "fx_fallback_modules": sorted(fx_fallback_modules)[: body.module_limit],
        "sample_presets": sample_presets[: body.module_limit],
        "warnings": warnings,
    }
