"""Merge decoded Xbox 360 meshes and normalized mesh comparisons into the vector pack."""

import argparse
import gzip
import json
import math
from pathlib import Path
from subprocess import run
from tempfile import NamedTemporaryFile, TemporaryDirectory


CATALOGUES = {"XboxOnePc": "packed", "FM2": "fm2", "FM3": "FM3", "FM4FH1": "FM4"}
PREFIX = {"FM2": 30000, "FM3": 31000, "FM4FH1": 32000}
MINIMUM_OVERLAP = 0.98
SQUARE_ID = 101
FIRST_VARIANT_ID = 30000
DISPLAY_NAMES = {
    ("FM2", 112): "Thick circle frame",
    ("FM2", 113): "Thick triangle frame",
    ("FM2", 114): "Thick right triangle frame",
    ("FM2", 115): "Thick hexagon frame",
    ("FM2", 116): "Thick octagon frame",
    ("FM2", 117): "Thick cut square frame",
    ("FM2", 119): "Thick half circle frame",
    ("FM2", 120): "Shield frame",
    ("FM2", 132): "Thick crescent",
    ("FM2", 135): "Notched arrow tip",
    ("FM2", 136): "Open hexagon frame",
    ("FM2", 138): "Quarter circle corner",
    ("FM2", 140): "Jagged arch",
    ("FM2", 204): "Concentric ring block",
    ("FM2", 205): "Dotted halftone streak",
    ("FM2", 225): "Gradient twin lines",
    ("FM2", 309): "Staggered squares",
    ("FM2", 310): "Rough diagonal checkerboard",
    ("FM2", 316): "Double chevron tread",
    ("FM2", 318): "Scalloped triple stripe",
    ("FM2", 321): "Jagged star stripe",
    ("FM2", 331): "Cracked twin stripes",
    ("FM2", 338): "Scrollwork border",
    ("FM2", 340): "Tapered target rings",
    ("FM2", 419): "Pixelated wave stripe",
    ("FM2", 420): "Ragged stripe stack",
    ("FM2", 739): "Solid paint splat",
    ("FM2", 833): "Curved Tribal Pattern 7",
}


def read_json(path):
    data = path.read_bytes()
    return json.loads(gzip.decompress(data) if path.suffix == ".gz" else data)


def read_matches(directory, meshes):
    comparisons = {}
    profiles = list(CATALOGUES)
    for index, source in enumerate(profiles):
        for target in profiles[index:]:
            path = directory / f"{CATALOGUES[source]}-{CATALOGUES[target]}-matches.tsv"
            for line in path.read_text(encoding="utf-8").splitlines():
                left, right, score = line.split()
                left, right, score = int(left), int(right), float(score)
                if score >= MINIMUM_OVERLAP and left in meshes[source] and right in meshes[target]:
                    comparisons.setdefault((source, left, target), {})[right] = score
                    comparisons.setdefault((target, right, source), {})[left] = score
    return comparisons


def variant_id(profile, native):
    if native < 1000 and PREFIX[profile] + native < 32768:
        return PREFIX[profile] + native
    if 801 <= native <= 840:
        return PREFIX[profile] + native - 660
    if 901 <= native <= 940:
        return PREFIX[profile] + native - 660
    if 2101 <= native <= 2140:
        return PREFIX[profile] + native - 2100
    if 2201 <= native <= 2240:
        return PREFIX[profile] + native - 2160
    raise ValueError(f"No variant ID reserved for {profile} shape {native}")


def model_bounds(model):
    vertices = model["vertices"]
    left = min(v[0] for v in vertices)
    top = min(v[1] for v in vertices)
    return [left, top, max(v[0] for v in vertices) - left, max(v[1] for v in vertices) - top]


def same_measurements(first, second):
    return all(math.isclose(a, b, rel_tol=1e-6, abs_tol=1e-4)
               for a, b in zip(model_bounds(first) + first["size"], model_bounds(second) + second["size"]))


def align_bounds(source, target):
    scale_x = target[2] / source[2]
    scale_y = target[3] / source[3]
    return scale_x, scale_y, target[0] - source[0] * scale_x, target[1] - source[1] * scale_y


def refit_measurements(fit, old_source, source, old_target, target, bounds):
    a, b, x, c, d, y = fit
    sx, sy, dx, dy = align_bounds(bounds[old_source], bounds[source])
    tx, ty, ox, oy = align_bounds(bounds[target], bounds[old_target])
    return [sx * a * tx, sx * b * ty, sx * (a * ox + b * oy + x) + dx,
            sy * c * tx, sy * d * ty, sy * (c * ox + d * oy + y) + dy]


def extend_measurement_matches(registry, replacements, variants):
    for profile, by_previous in replacements.items():
        catalogue = registry[profile]
        matches = {int(source): by_previous[target] for source, target in catalogue["matches"].items()}
        matches.update(by_previous)
        catalogue["matches"] = dict(sorted(
            (variant, target) for source, target in matches.items()
            for variant in variants.get(source, (source,))))
        remaps = catalogue.get("remaps", {})
        catalogue["remaps"] = dict(sorted(
            (variant, list(dict.fromkeys(by_previous[target] for target in targets)))
            for source, targets in remaps.items()
            for variant in variants.get(int(source), (int(source),))))


def extend_measurement_fits(registry, variants, bounds):
    transforms = registry.setdefault("remapTransforms", {})
    additional = {}
    for source, targets in transforms.items():
        old_source = int(source)
        for target, fit in targets.items():
            old_target = int(target)
            for new_source in variants.get(old_source, (old_source,)):
                for new_target in variants.get(old_target, (old_target,)):
                    if new_source == new_target or (new_source, new_target) == (old_source, old_target):
                        continue
                    additional.setdefault(str(new_source), {})[str(new_target)] = refit_measurements(
                        fit, old_source, new_source, old_target, new_target, bounds)
    for source, targets in additional.items():
        transforms.setdefault(source, {}).update(targets)


def add_native_measurements(registry, packed_shapes, names, meshes, previous=None, previous_shapes=None):
    replacements = {}
    variants = {}
    native_models = {}
    legacy_ids = registry.setdefault("legacyNativeIds", {})
    reserved = set(packed_shapes) | {int(key) for key in registry["aliases"]}
    available = iter(editor for editor in range(30900, 31000) if editor not in reserved)
    for profile in CATALOGUES:
        catalogue = registry[profile]
        replacements[profile] = by_previous = {}
        if profile not in meshes:
            by_previous.update({editor: editor for editor in catalogue["shapes"].values()})
            continue
        for key, old_editor in catalogue["shapes"].items():
            native = int(key)
            model = meshes[profile][native]
            if same_measurements(model, packed_shapes[old_editor]):
                by_previous[old_editor] = old_editor
                native_models.setdefault(native, []).append((model, old_editor))
                continue
            editor = next((editor for data, editor in native_models.get(native, ()) if data == model), None)
            if editor is None:
                prior_id = (previous or {}).get(profile, {}).get("shapes", {}).get(str(native))
                if prior_id not in packed_shapes and (previous_shapes or {}).get(prior_id) == model:
                    editor = prior_id
                    registry["aliases"].pop(editor, None)
                else:
                    editor = variant_id(profile, native)
                    if editor in reserved:
                        editor = next(available)
                reserved.add(editor)
                packed_shapes[editor] = model
                native_models.setdefault(native, []).append((model, editor))
                if old_editor >= FIRST_VARIANT_ID:
                    name = names[str(old_editor)]["name"]
                else:
                    base_name = names.get(str(old_editor), {}).get("name", model["source"])
                    label = "FM3/FM4/FH1" if meshes["FM4FH1"].get(native) == model else profile
                    name = f"{base_name} ({label})"
                names[str(editor)] = {"name": name}
            catalogue["shapes"][key] = editor
            by_previous[old_editor] = editor
            variants.setdefault(old_editor, {old_editor}).add(editor)
            if old_editor >= FIRST_VARIANT_ID:
                legacy_ids[str(old_editor)] = native

    if variants:
        bounds = {key: model_bounds(model) for key, model in sorted(packed_shapes.items())}
        registry["bounds"] = bounds
        extend_measurement_matches(registry, replacements, variants)
        extend_measurement_fits(registry, variants, bounds)


def read_legacy_meshes(directory):
    meshes = {profile: {int(key): value for key, value in read_json(
        directory / f"{CATALOGUES[profile]}-meshes.json").items()} for profile in PREFIX}
    horizon = directory / "FH1-meshes.json"
    if horizon.exists() and {int(key): value for key, value in read_json(horizon).items()} != meshes["FM4FH1"]:
        raise ValueError("FM4 and FH1 have different meshes in the supplied catalogues")
    return meshes


def encode_json(value, compact=True):
    return (json.dumps(value, ensure_ascii=False, allow_nan=False,
                       separators=(",", ":") if compact else None, indent=None if compact else 2)
            + "\n").encode("utf-8")


def write_asset(path, content):
    with NamedTemporaryFile(dir=path.parent, delete=False) as file:
        staged = Path(file.name)
        try:
            file.write(content)
        except Exception:
            file.close()
            staged.unlink(missing_ok=True)
            raise
    try:
        staged.replace(path)
    finally:
        staged.unlink(missing_ok=True)


def previous_ids(previous, catalogues, packed_shapes):
    replacements = {}
    for profile in PREFIX:
        for native, old_id in previous.get(profile, {}).get("shapes", {}).items():
            current = catalogues[profile].get(int(native))
            if old_id >= FIRST_VARIANT_ID and current is not None and old_id != current:
                replacements[old_id] = current

    aliases = {int(old_id): replacements.get(target, target)
               for old_id, target in previous.get("aliases", {}).items()}
    aliases.update(replacements)
    return {old_id: target for old_id, target in sorted(aliases.items())
            if old_id not in packed_shapes and target in packed_shapes}


def add_fitted_remaps(registry, shapes, fits):
    native = {editor: slot for game in CATALOGUES
              for slot, editor in registry[game]["shapes"].items()}
    by_source = {}
    matrices = {}
    for source, target, score, *transform in fits:
        if source not in shapes or target not in shapes:
            raise ValueError(f"Remap references missing geometry: {source} -> {target}")
        if score < 0.95 and native.get(source, source) != native.get(target, target):
            continue
        by_source.setdefault(source, []).append((target, score))
        matrices.setdefault(source, {})[target] = transform

    for profile in CATALOGUES:
        catalogue = registry[profile]
        native_ids = {editor: native for native, editor in catalogue["shapes"].items()}
        recommendations = {}
        for source, candidates in by_source.items():
            source_slot = native.get(source, source)
            verified = catalogue["matches"].get(source)
            ranked = [
                (score + 0.01 * (native_ids[target] == source_slot) + 0.005 * (target == verified), -target)
                for target, score in candidates if target in native_ids
            ]
            if ranked:
                recommendations[source] = [-target for _, target in sorted(ranked, reverse=True)]
        catalogue["remaps"] = recommendations
    registry["remapTransforms"] = matrices


def write_pack_assets(assets, pack, packed_shapes, names, registry):
    pack["shapes"] = dict(sorted(packed_shapes.items()))
    pack["shape_count"] = len(packed_shapes)
    pack["shape_id_to_modelbin"] = {key: value["source"] for key, value in pack["shapes"].items()}
    write_asset(assets / "shape_geometry.json.gz", gzip.compress(encode_json(pack), compresslevel=9, mtime=0))
    write_asset(assets / "shape_names.json", encode_json(names, compact=False))
    write_asset(assets / "shape_catalogues.json", encode_json(registry))


def update_native_measurements(directory, assets):
    pack = read_json(assets / "shape_geometry.json.gz")
    names = read_json(assets / "shape_names.json")
    registry = read_json(assets / "shape_catalogues.json")
    packed_shapes = {int(key): value for key, value in pack["shapes"].items()}
    previous_count = len(packed_shapes)
    add_native_measurements(registry, packed_shapes, names, read_legacy_meshes(directory))
    write_pack_assets(assets, pack, packed_shapes, names, registry)
    print(f"Added {len(packed_shapes) - previous_count} native-measurement variants")


def repack(directory, assets, fit_tool=None):
    pack_path = assets / "shape_geometry.json.gz"
    names_path = assets / "shape_names.json"
    registry_path = assets / "shape_catalogues.json"
    pack = read_json(pack_path)
    names = read_json(names_path)
    previous = read_json(registry_path) if registry_path.exists() else {}
    previous_shapes = {int(key): value for key, value in pack["shapes"].items()}
    base = {key: value for key, value in previous_shapes.items() if key < FIRST_VARIANT_ID}
    names = {key: value for key, value in names.items() if int(key) < FIRST_VARIANT_ID}
    meshes = {"XboxOnePc": base}
    meshes.update(read_legacy_meshes(directory))
    comparisons = read_matches(directory, meshes)
    fm2_scale = base[SQUARE_ID]["size"][0] / meshes["FM2"][SQUARE_ID]["size"][0]
    shared_later = {native for native, model in meshes["FM3"].items()
                    if meshes["FM4FH1"].get(native) == model}
    packed_shapes = dict(base)
    catalogues = {"XboxOnePc": {native: native for native in base if not 1001 <= native <= 1240}}
    for profile in PREFIX:
        shapes = catalogues[profile] = {}
        for native, model in sorted(meshes[profile].items()):
            matches = comparisons.get((profile, native, "XboxOnePc"), {})
            if native in matches:
                shapes[native] = native
                continue
            if profile == "FM4FH1" and native in shared_later:
                shapes[native] = catalogues["FM3"][native]
                continue
            editor = variant_id(profile, native)
            if editor in packed_shapes or not FIRST_VARIANT_ID <= editor < 32768:
                raise ValueError(f"Conflicting variant ID {editor} for {profile} shape {native}")
            shapes[native] = editor
            packed_shapes[editor] = {key: model[key] for key in ("source", "size", "vertices", "triangles")}
            if profile == "FM2":
                packed_shapes[editor]["vertices"] = [(x * fm2_scale, y * fm2_scale, alpha)
                                                    for x, y, alpha in model["vertices"]]
                packed_shapes[editor]["size"] = [value * fm2_scale for value in model["size"]]
            packed_shapes[editor]["legacy_size"] = [round(value) for value in packed_shapes[editor]["size"]]
            similar = max(matches, key=matches.get, default=native)
            name = names.get(str(similar), {}).get("name", model["source"])
            label = "FM3/FM4/FH1" if profile == "FM3" and native in shared_later else profile
            names[str(editor)] = {"name": DISPLAY_NAMES.get((profile, native), f"{name} ({label})")}

    registry = {"aliases": previous_ids(previous, catalogues, packed_shapes),
                "bounds": {key: model_bounds(model) for key, model in sorted(packed_shapes.items())}}
    for target, ids in catalogues.items():
        proposals = {}
        for source, source_shapes in catalogues.items():
            for native, editor in source_shapes.items():
                candidates = comparisons.get((source, native, target), {})
                if native in ids and editor == ids[native]:
                    candidates = {**candidates, native: 1}
                for target_native, score in candidates.items():
                    if target_native in ids:
                        proposal = (target_native == native, score, -target_native, ids[target_native])
                        if editor not in proposals or proposal > proposals[editor]:
                            proposals[editor] = proposal
        registry[target] = {"shapes": ids,
                            "matches": {key: entry[-1] for key, entry in sorted(proposals.items())}}

    if fit_tool is not None:
        with TemporaryDirectory(dir=directory) as staging:
            meshes_path = Path(staging) / "meshes.json"
            fits_path = Path(staging) / "fits.json"
            meshes_path.write_bytes(encode_json(packed_shapes))
            run([fit_tool.resolve(), meshes_path, fits_path], check=True)
            add_fitted_remaps(registry, packed_shapes, read_json(fits_path))

    add_native_measurements(registry, packed_shapes, names,
                            {key: value for key, value in meshes.items() if key in PREFIX}, previous, previous_shapes)
    if "FH2" in previous:
        registry["FH2"] = previous["FH2"]
    write_pack_assets(assets, pack, packed_shapes, names, registry)
    print(f"Packed {len(packed_shapes) - len(base)} legacy variants; "
          + ", ".join(f"{key}: {len(value)} shapes" for key, value in catalogues.items()))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mesh_comparison_dir", type=Path)
    parser.add_argument("--assets", type=Path, default=Path("assets/vector"))
    parser.add_argument("--fit-tool", type=Path, help="Path to the fls_fit_shape_remappings executable")
    parser.add_argument("--update-native-measurements", action="store_true",
                        help="Update existing catalogues from decoded Xbox 360 meshes")
    options = parser.parse_args()
    if options.update_native_measurements:
        update_native_measurements(options.mesh_comparison_dir, options.assets)
    else:
        repack(options.mesh_comparison_dir, options.assets, options.fit_tool)
