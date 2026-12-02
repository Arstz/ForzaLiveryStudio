import argparse
import json
from pathlib import Path
import sqlite3
import struct
import sys
import zipfile

from append_tyre_names import DATABASES, format_catalog, read_string_table, read_terminated_string


MODEL_GAMES = ("FM5", "FH2", "FM6", "FH3", "FM7", "FH4", "FH5", "FM2023", "FH6")
PARTS = {
    9: ("RearWing", "Rear Wing", "List_UpgradeRearWing"),
    34: ("FrontBumper", "Front Bumper", "List_UpgradeCarBodyFrontBumper"),
    35: ("RearBumper", "Rear Bumper", "List_UpgradeCarBodyRearBumper"),
    36: ("Hood", "Hood", "List_UpgradeCarBodyHood"),
    37: ("SideSkirts", "Side Skirts", "List_UpgradeCarBodySideSkirt"),
}
LEVEL_NAMES = {0: "Stock", 1: "Street", 2: "Sport", 3: "Race"}
FH3_FILENAME_DECODE = str.maketrans(
    "l`^6qv{@$7sbg8huf4~1='m]!,y_[0wk(2j};+", "abcdefghijklmnopqrstuvwxyz_-0123456789"
)


def read_lsb2(data):
    values_offset, names_offset, comments_offset = struct.unpack_from("<III", data, 20)
    value_count = struct.unpack_from("<I", data, values_offset + 4)[0]
    name_count = struct.unpack_from("<I", data, names_offset + 4)[0]
    values_start = values_offset + 8 + value_count * 6
    names_start = names_offset + 8 + name_count * 8
    if not values_start + 6 <= names_offset <= names_start <= comments_offset <= len(data):
        raise ValueError("Invalid LSB2 table offsets")
    values = {
        key: read_terminated_string(data, values_start + 6 + 2 * offset, names_offset, "utf-16-le")
        for key, offset in struct.iter_unpack("<HI", data[values_offset + 8:values_start])
    }
    names = {
        key: read_terminated_string(data, names_start + offset, comments_offset, "utf-8")
        for key, _, offset in struct.iter_unpack("<HHI", data[names_offset + 8:names_start])
    }
    return values, names


def decode_strings(data):
    if data.startswith(b"LSB2"):
        values, names = read_lsb2(data)
    else:
        layouts = {b"\x00\x03": (4, "utf-16-le"), b"\x00\x04": (132, "utf-16-le"),
                   b"\x00\x08": (132, "utf-8")}
        if data[:2] not in layouts:
            raise ValueError("Unsupported string table layout")
        header, encoding = layouts[data[:2]]
        values, names = (read_string_table(data, offset, encoding)
                         for offset in struct.unpack_from("<II", data, header))
    if values.keys() != names.keys():
        raise ValueError("String-table names and values differ")
    return {name: values[key] for key, name in names.items()}


def load_strings(path, game):
    with zipfile.ZipFile(path) as archive:
        entries = {name.casefold(): name for name in archive.namelist()}
        if game == "FH3" and "list_partmanufacturer.str" not in entries:
            entries = {name.translate(FH3_FILENAME_DECODE): entry for name, entry in entries.items()}
        return (decode_strings(archive.read(entries["list_partmanufacturer.str"])),
                decode_strings(archive.read(entries["upgrades.str"])))


def upgrade_labels(database, strings):
    columns = {row[1] for row in database.execute("PRAGMA table_info(UpgradeTypes)")}
    type_column = "PartEnum" if "PartEnum" in columns else "PartName"
    type_ids = {native: code for code, (native, _, _) in PARTS.items()}
    labels = {}
    for part, level, upgrade in database.execute(
        f"SELECT t.{type_column}, u.Level, u.Id FROM Upgrades u JOIN UpgradeTypes t ON t.Id=u.TypeId"
    ):
        code = part if type_column == "PartEnum" else type_ids.get(part)
        label = strings.get(f"IDS_Name_{upgrade}")
        if code in PARTS and label:
            labels[code, level] = label
    return labels


def part_rows(database, code, table):
    if code == 9:
        car_join = "JOIN Data_Car c ON c.Id=p.Ordinal"
    else:
        car_join = ("JOIN List_UpgradeCarBody b ON b.CarBodyID=p.CarBodyID "
                    "JOIN Data_Car c ON c.Id=b.Ordinal")
    return database.execute(
        f"SELECT c.MediaName, p.Id, p.Level, p.ManufacturerId, m.PartManufacturer FROM {table} p "
        f"{car_join} LEFT JOIN List_PartManufacturer m ON m.Id=p.ManufacturerId ORDER BY c.MediaName,p.Id"
    )


def option_name(code, level, supplier_id, supplier, manufacturers, labels):
    part = PARTS[code][1]
    label = labels.get((code, level))
    if not label or label in LEVEL_NAMES.values():
        label = f"{label or LEVEL_NAMES.get(level, f'Level {level}')} {part}"
    if not supplier or supplier_id in (0, 1):
        return label
    if supplier.startswith("_&"):
        supplier = manufacturers.get(f"IDS_PartManufacturer_{supplier_id}", "")
    supplier = supplier.strip()
    if not supplier or supplier.casefold() in ("null", "none", "stock"):
        return label
    return f"{supplier} - {label}"


def export_game(path, manufacturers, upgrades):
    options = {}
    with sqlite3.connect(path.resolve().as_uri() + "?mode=ro", uri=True) as database:
        labels = upgrade_labels(database, upgrades)
        for code, (_, _, table) in PARTS.items():
            for model, option_id, level, supplier_id, supplier in part_rows(database, code, table):
                if not model:
                    continue
                part = f"{code}:{option_id}"
                option = model, part
                name = option_name(code, level, supplier_id, supplier, manufacturers, labels)
                if option in options and options[option] != name:
                    raise ValueError(f"Conflicting part names for {model}/{part}")
                options[option] = name
    return options


def update_catalog(catalog, game, options):
    models = {model.casefold(): model for model in catalog}
    count = 0
    for (model, part), name in options.items():
        entry = catalog.setdefault(models.setdefault(model.casefold(), model), {})
        if name != entry.get(part):
            entry.setdefault("games", {}).setdefault(game, {})[part] = name
            count += 1
        elif game in entry.get("games", {}):
            overrides = entry["games"][game]
            overrides.pop(part, None)
            if not overrides:
                del entry["games"][game]
            if not entry["games"]:
                del entry["games"]
    return count


def string_archive(value):
    game, separator, path = value.partition("=")
    if separator and game.upper() in MODEL_GAMES and path:
        return game.upper(), Path(path)
    raise argparse.ArgumentTypeError("Expected a supported GAME=path to EN.zip")


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description="Resolve exterior part names from GameDB and English string tables.")
    parser.add_argument("--databases", type=Path, default=root / "tests/GameDB")
    parser.add_argument("--output", type=Path, default=root / "assets/cars/part_names.json")
    parser.add_argument("--strings", action="append", required=True, type=string_archive, metavar="GAME=EN.zip")
    args = parser.parse_args()
    try:
        original = args.output.read_text(encoding="utf-8")
        catalog = json.loads(original)
        archives = dict(args.strings)
        for game in MODEL_GAMES:
            if game not in archives:
                continue
            names = export_game(args.databases / DATABASES[game], *load_strings(archives[game], game))
            count = update_catalog(catalog, game, names)
            print(f"{game}: {count} overrides for {len(names)} part names")
        output = format_catalog(catalog)
        if output != original:
            args.output.write_text(output, encoding="utf-8", newline="\n")
        return 0
    except (OSError, ValueError, KeyError, sqlite3.Error, struct.error, zipfile.BadZipFile) as error:
        print(f"Error: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
