#!/usr/bin/env python3
"""
Generates managed/src/main/resources/gcp_disk_limits.json, the per machine type disk limits that
GCPDiskLimits reads. GCP has no API for these, so they are parsed from Google's docs:

  Hyperdisk Balanced and Extreme: the #hdb-perf and #hdx-perf tables of HYPERDISK_URL.
  Persistent (zonal pd-ssd): the pd-ssd table of each series under #machine-type-disk-limits of
  PERSISTENT_URL. Reads and writes are published separately, so the minimum of the two is kept.

Exits non-zero, without writing, on any row or table it does not recognise, so a change in the
docs' layout fails loudly instead of producing a partial file.
"""
import argparse
import json
import logging
import os
import re
import sys
from html.parser import HTMLParser
from urllib.request import Request, urlopen

HYPERDISK_URL = "https://cloud.google.com/compute/docs/disks/hyperdisk-perf-limits"
PERSISTENT_URL = "https://cloud.google.com/compute/docs/disks/performance"
YW_DIR = os.path.abspath(os.path.dirname(os.path.dirname(os.path.realpath(__file__))))
OUTPUT_FILE = os.path.join(YW_DIR, "src/main/resources/gcp_disk_limits.json")

MAX_LINE_LENGTH = 100

HYPERDISK_SECTIONS = {"Hyperdisk_Balanced": "hdb-perf", "Hyperdisk_Extreme": "hdx-perf"}
PERSISTENT_SECTION = "machine-type-disk-limits"

UNITS = ("MiB/s", "MB/s")
NAME_CORRECTIONS = {
    "x4-24t-1440-metal": "x4-1440-24t-metal",
    "x4-32t-1920-metal": "x4-1920-32t-metal",
}
MACHINE_TYPE_RE = re.compile(r"^[a-z0-9]+(-[a-z0-9]+)+$")
SERIES_RE = re.compile(r"^[a-z0-9]+$")
CLUSTER_DIRECTOR_SUFFIX = "-cd"


class ParseError(Exception):
    pass


class DocParser(HTMLParser):
    """
    Collects the headings (with ids) and tables of a page, in document order. Footnote markers
    (<sup>) and HTML comments are dropped.
    """

    def __init__(self):
        super().__init__(convert_charrefs=True)
        # Each item is ("heading", id, text, level) or ("table", rows); a row is a list of
        # (is_header_cell, text).
        self.items = []
        self._heading = None
        self._table = None
        self._row = None
        self._cell = None
        self._sup_depth = 0

    def handle_starttag(self, tag, attrs):
        attrs = dict(attrs)
        if tag in ("h2", "h3", "h4", "h5") and attrs.get("id"):
            self._heading = [attrs["id"], [], int(tag[1])]
        elif tag == "table":
            self._table = []
        elif tag == "tr" and self._table is not None:
            self._row = []
        elif tag in ("td", "th") and self._row is not None:
            self._cell = [tag == "th", []]
        elif tag == "sup":
            self._sup_depth += 1

    def handle_endtag(self, tag):
        if tag in ("h2", "h3", "h4", "h5") and self._heading is not None:
            self.items.append(("heading", self._heading[0], _clean("".join(self._heading[1])),
                               self._heading[2]))
            self._heading = None
        elif tag == "table" and self._table is not None:
            self.items.append(("table", self._table))
            self._table = None
        elif tag == "tr" and self._row is not None:
            self._table.append(self._row)
            self._row = None
        elif tag in ("td", "th") and self._cell is not None:
            self._row.append((self._cell[0], _clean("".join(self._cell[1]))))
            self._cell = None
        elif tag == "sup":
            self._sup_depth = max(0, self._sup_depth - 1)

    def handle_data(self, data):
        if self._sup_depth:
            return
        if self._cell is not None:
            self._cell[1].append(data)
        if self._heading is not None:
            self._heading[1].append(data)


def _clean(text):
    return re.sub(r"\s+", " ", text).strip()


def fetch(url):
    request = Request(url, headers={"User-Agent": "yugabyte-gcp-disk-limits"})
    with urlopen(request, timeout=60) as response:
        return response.read().decode("utf-8")


def parse_doc(html):
    parser = DocParser()
    parser.feed(html)
    parser.close()
    return parser.items


def section(items, heading_id):
    """
    Returns the items under the heading with the given id, up to the next heading of the same or
    a higher level.
    """
    for index, item in enumerate(items):
        if item[0] == "heading" and item[1] == heading_id:
            level = item[3]
            result = []
            for following in items[index + 1:]:
                if following[0] == "heading" and following[3] <= level:
                    break
                result.append(following)
            return result
    raise ParseError("Section #{} not found".format(heading_id))


def first_table(items, heading_id):
    tables = [item[1] for item in section(items, heading_id) if item[0] == "table"]
    if not tables:
        raise ParseError("No table under #{}".format(heading_id))
    return tables[0]


def parse_number(text, where):
    match = re.match(r"^(?:Up to )?(\d{1,3}(?:,\d{3})*|\d+)$", text)
    if not match:
        raise ParseError("{}: '{}' is not a number".format(where, text))
    return int(match.group(1).replace(",", ""))


def parse_unit(header, where):
    for unit in UNITS:
        if "(" + unit + ")" in header:
            return unit
    raise ParseError("{}: no known throughput unit in header '{}'".format(where, header))


def limit(iops, throughput, unit):
    return {"iops": iops, "throughput": throughput, "unit": unit}


def row(min_vcpus, max_vcpus, value):
    return dict({"min_vcpus": min_vcpus, "max_vcpus": max_vcpus}, **value)


class Tables:
    """
    The lookup tables of one storage type.
    A machine type for Cluster Director ends in -cd. Its row can carry different limits
    from the machine type it is built on, so those rows go into a second set of tables,
    cluster_director, keyed without the suffix. GCPDiskLimits looks a -cd machine type up there
    first.
    """

    def __init__(self, name, cluster_director=True):
        self.name = name
        self.by_name = {}
        self.metal = {}
        self.vcpu = {}
        self.cluster_director = (Tables(name + " Cluster Director", cluster_director=False)
                                 if cluster_director else None)

    def for_machine_type(self, key):
        """Returns the tables the row for key goes into, and key without the -cd suffix."""
        if self.cluster_director is not None and key.endswith(CLUSTER_DIRECTOR_SUFFIX):
            return self.cluster_director, key[:-len(CLUSTER_DIRECTOR_SUFFIX)]
        return self, key

    def add_name(self, machine_type, value):
        self._put(self.by_name, machine_type, value, machine_type)

    def add_row(self, table, series, min_vcpus, max_vcpus, value):
        rows = table.setdefault(series, {})
        self._put(rows, min_vcpus, row(min_vcpus, max_vcpus, value),
                  "{} {} vCPUs".format(series, min_vcpus))

    def _put(self, table, key, value, label):
        existing = table.get(key)
        if existing is not None and existing != value:
            raise ParseError("{}: conflicting rows for {}: {} and {}".format(
                self.name, label, existing, value))
        table[key] = value

    def finish(self):
        for table in (self.metal, self.vcpu):
            for series, rows in table.items():
                check_no_overlap(self.name, series, rows)
        if self.cluster_director is not None:
            self.cluster_director.finish()

    def to_json(self):
        def rows_json(table):
            return {series: [rows[key] for key in sorted(rows)] for series, rows in table.items()}

        result = {
            "by_name": self.by_name,
            "metal": rows_json(self.metal),
            "vcpu": rows_json(self.vcpu),
        }
        if self.cluster_director is not None:
            result["cluster_director"] = self.cluster_director.to_json()
        return result


def check_no_overlap(name, series, rows):
    previous = None
    for min_vcpus in sorted(rows):
        value = rows[min_vcpus]
        max_vcpus = value["max_vcpus"]
        if max_vcpus is not None and max_vcpus < min_vcpus:
            raise ParseError("{}: {} row {}-{} is empty".format(name, series, min_vcpus, max_vcpus))
        if previous is not None and (previous["max_vcpus"] is None
                                     or previous["max_vcpus"] >= min_vcpus):
            raise ParseError("{}: {} rows starting at {} and {} overlap".format(
                name, series, previous["min_vcpus"], min_vcpus))
        previous = value


def parse_hyperdisk(items, storage_type, heading_id):
    tables = Tables(storage_type)
    table = first_table(items, heading_id)
    unit = None
    lssd_metal = []
    for cells in table:
        texts = [text for _, text in cells]
        while texts and not texts[-1]:
            texts.pop()
        if all(is_header for is_header, _ in cells):
            if len(texts) == 3:
                unit = parse_unit(texts[2], storage_type)
            continue
        if len(texts) == 1:
            # Series heading row such as "C4D".
            continue
        if len(texts) != 3 or unit is None:
            raise ParseError("{}: unexpected row {}".format(storage_type, texts))
        where = "{} row '{}'".format(storage_type, texts[0])
        value = limit(parse_number(texts[1], where), parse_number(texts[2], where), unit)
        label = _clean(texts[0].replace("(Preview)", ""))
        target, key = tables.for_machine_type(label)

        match = re.match(r"^([a-z0-9]+)-\*-(\d+)$", key)
        if match:
            vcpus = int(match.group(2))
            target.add_row(target.vcpu, match.group(1), vcpus, vcpus, value)
            continue
        match = (re.match(r"^([a-z0-9]+)-\*-(\d+)-metal$", key)
                 or re.match(r"^([a-z0-9]+)-(\d+)-\*-metal$", key))
        if match:
            vcpus = int(match.group(2))
            target.add_row(target.metal, match.group(1), vcpus, vcpus, value)
            continue
        match = re.match(r"^([a-z0-9]+)-\*-(\d+)-lssd-metal$", key)
        if match:
            # Looked up through the metal table, since the machine type name ends in -metal.
            lssd_metal.append((target, match.group(1), int(match.group(2)), value))
            continue
        match = (re.match(r"^Custom ([A-Za-z0-9]+) types with (\d+) vCPUs$", key)
                 or re.match(r"^Custom ([A-Za-z0-9]+) types with (\d+) to (\d+) vCPUs$", key))
        if match:
            min_vcpus = int(match.group(2))
            max_vcpus = int(match.group(match.lastindex))
            target.add_row(target.vcpu, match.group(1).lower(), min_vcpus, max_vcpus, value)
            continue
        if MACHINE_TYPE_RE.match(key):
            target.add_name(NAME_CORRECTIONS.get(key, key), value)
            continue
        raise ParseError("{}: unrecognised machine type '{}'".format(storage_type, label))

    for target, series, vcpus, value in lssd_metal:
        target.add_row(target.metal, series, vcpus, vcpus, value)
    if not tables.by_name or not tables.vcpu:
        raise ParseError("{}: table under #{} is incomplete".format(storage_type, heading_id))
    tables.finish()
    return tables


def parse_persistent(items):
    tables = Tables("Persistent")
    series_title = None
    in_pd_ssd = False
    pd_ssd_tables = 0
    for item in section(items, PERSISTENT_SECTION):
        if item[0] == "heading":
            heading_id, title = item[1], item[2]
            if heading_id.startswith("pd-"):
                in_pd_ssd = re.match(r"^pd-ssd(_\d+)?$", heading_id) is not None
                continue
            if title.lower().endswith(" instances"):
                series_title = title
                in_pd_ssd = False
                continue
            # The next h2 ends the per-series section.
            break
        if not in_pd_ssd:
            continue
        in_pd_ssd = False
        pd_ssd_tables += 1
        parse_pd_ssd_table(tables, series_title, item[1])
    if pd_ssd_tables == 0:
        raise ParseError("Persistent: no pd-ssd tables under #{}".format(PERSISTENT_SECTION))
    tables.finish()
    return tables


def parse_pd_ssd_table(tables, series_title, table):
    where = "Persistent ({})".format(series_title)
    header = [text for _, text in table[0]]
    if len(header) != 5 or not all(is_header for is_header, _ in table[0]):
        raise ParseError("{}: unexpected header {}".format(where, header))
    unit = parse_unit(header[3], where)
    if parse_unit(header[4], where) != unit:
        raise ParseError("{}: read and write throughput use different units".format(where))
    series = series_title.split(" ")[0].lower() if series_title else None

    rows = []
    for cells in table[1:]:
        texts = [text for _, text in cells]
        while texts and not texts[-1]:
            texts.pop()
        if len(texts) != 5:
            raise ParseError("{}: unexpected row {}".format(where, texts))
        row_where = "{} row '{}'".format(where, texts[0])
        iops = min(parse_number(texts[1], row_where), parse_number(texts[2], row_where))
        throughput = min(parse_number(texts[3], row_where), parse_number(texts[4], row_where))
        rows.append((texts[0], limit(iops, throughput, unit)))

    vcpu_rows = []
    for key, value in rows:
        match = re.match(r"^(\d+)$", key)
        if match:
            vcpu_rows.append((int(key), int(key), value))
            continue
        match = re.match(r"^(\d+) ?(?:-|to) ?(\d+)$", key)
        if match:
            vcpu_rows.append((int(match.group(1)), int(match.group(2)), value))
            continue
        match = re.match(r"^(\d+) or more$", key)
        if match:
            vcpu_rows.append((int(match.group(1)), None, value))
            continue
        if MACHINE_TYPE_RE.match(key):
            target, name = tables.for_machine_type(key)
            target.add_name(name, value)
            continue
        raise ParseError("{}: unrecognised row '{}'".format(where, key))

    if not vcpu_rows:
        return
    if not series or not SERIES_RE.match(series):
        raise ParseError("{}: cannot tell the series of a vCPU table".format(where))
    for min_vcpus, max_vcpus, value in vcpu_rows:
        tables.add_row(tables.vcpu, series, min_vcpus, max_vcpus, value)


def to_json_text(document):
    """JSON with one line per limit, so a refresh diff shows one line per changed row. A limit that
    would not fit in MAX_LINE_LENGTH gets one line per field instead."""

    def dump(value, indent, used):
        pad = "  " * indent
        if isinstance(value, dict) and value and all(
                not isinstance(v, (dict, list)) for v in value.values()):
            one_line = json.dumps(value)
            if used + len(one_line) <= MAX_LINE_LENGTH:
                return one_line
            entries = ["{}  {}: {}".format(pad, json.dumps(key), json.dumps(field))
                       for key, field in value.items()]
            return "{\n" + ",\n".join(entries) + "\n" + pad + "}"
        if isinstance(value, dict):
            entries = []
            for key in sorted(value):
                prefix = "{}  {}: ".format(pad, json.dumps(key))
                entries.append(prefix + dump(value[key], indent + 1, len(prefix) + 1))
            return "{\n" + ",\n".join(entries) + "\n" + pad + "}" if entries else "{}"
        if isinstance(value, list):
            prefix = pad + "  "
            entries = [prefix + dump(item, indent + 1, len(prefix) + 1) for item in value]
            return "[\n" + ",\n".join(entries) + "\n" + pad + "]" if entries else "[]"
        return json.dumps(value)

    return dump(document, 0, 0) + "\n"


def generate(hyperdisk_html, persistent_html):
    hyperdisk_items = parse_doc(hyperdisk_html)
    document = {
        "sources": {"hyperdisk": HYPERDISK_URL, "persistent": PERSISTENT_URL},
        "Persistent": parse_persistent(parse_doc(persistent_html)).to_json(),
    }
    for storage_type, heading_id in HYPERDISK_SECTIONS.items():
        document[storage_type] = parse_hyperdisk(
            hyperdisk_items, storage_type, heading_id).to_json()
    return to_json_text(document)


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--hyperdisk-html", help="Read the Hyperdisk page from this file")
    parser.add_argument("--persistent-html", help="Read the Persistent Disk page from this file")
    parser.add_argument("--output", default=OUTPUT_FILE)
    args = parser.parse_args()
    logging.basicConfig(level=logging.INFO, format="%(message)s")

    def read(path, url):
        if path:
            with open(path, encoding="utf-8") as f:
                return f.read()
        logging.info("Fetching %s", url)
        return fetch(url)

    try:
        text = generate(read(args.hyperdisk_html, HYPERDISK_URL),
                        read(args.persistent_html, PERSISTENT_URL))
    except ParseError as e:
        logging.error("Not writing %s: %s", args.output, e)
        return 1
    with open(args.output, "w", encoding="utf-8") as f:
        f.write(text)
    logging.info("Wrote %s", args.output)
    return 0


if __name__ == "__main__":
    sys.exit(main())
