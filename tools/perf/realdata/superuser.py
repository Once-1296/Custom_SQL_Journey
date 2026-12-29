#!/usr/bin/env python3
"""Turns a Stack Exchange dump (Super User's, from archive.org) into tables every engine loads.

    tools/perf/realdata/superuser.py XML_DIR OUT_DIR

reads XML_DIR/{Users,Posts,...}.xml (the dump's files, extracted) and writes OUT_DIR/<table>.tsv
in PostgreSQL's COPY text format (tab-separated; tab, newline, carriage return and backslash
escaped as \\t, \\n, \\r and \\\\; \\N for a missing attribute), OUT_DIR/schema.sql (the tables, to
create before loading) and OUT_DIR/indexes.sql (to create after). Dates stay ISO 8601 text
("2009-07-15T06:27:46.723"), which sorts as time does and reads the same in every engine. The
XML's booleans ("True") become 1 and 0.
"""

import sys
import xml.etree.ElementTree as ET
from pathlib import Path

# table: (the dump's file, [(column, the XML attribute, type)]); every table's key is its id.
TABLES = {
    "users": ("Users", [
        ("id", "Id", "BIGINT"), ("reputation", "Reputation", "BIGINT"),
        ("creationdate", "CreationDate", "TEXT"), ("displayname", "DisplayName", "TEXT"),
        ("lastaccessdate", "LastAccessDate", "TEXT"), ("websiteurl", "WebsiteUrl", "TEXT"),
        ("location", "Location", "TEXT"), ("aboutme", "AboutMe", "TEXT"),
        ("views", "Views", "BIGINT"), ("upvotes", "UpVotes", "BIGINT"),
        ("downvotes", "DownVotes", "BIGINT"), ("accountid", "AccountId", "BIGINT")]),
    "posts": ("Posts", [
        ("id", "Id", "BIGINT"), ("posttypeid", "PostTypeId", "BIGINT"),
        ("acceptedanswerid", "AcceptedAnswerId", "BIGINT"), ("parentid", "ParentId", "BIGINT"),
        ("creationdate", "CreationDate", "TEXT"), ("score", "Score", "BIGINT"),
        ("viewcount", "ViewCount", "BIGINT"), ("body", "Body", "TEXT"),
        ("owneruserid", "OwnerUserId", "BIGINT"), ("lasteditoruserid", "LastEditorUserId", "BIGINT"),
        ("lasteditdate", "LastEditDate", "TEXT"), ("lastactivitydate", "LastActivityDate", "TEXT"),
        ("title", "Title", "TEXT"), ("tags", "Tags", "TEXT"),
        ("answercount", "AnswerCount", "BIGINT"), ("commentcount", "CommentCount", "BIGINT"),
        ("closeddate", "ClosedDate", "TEXT")]),
    "comments": ("Comments", [
        ("id", "Id", "BIGINT"), ("postid", "PostId", "BIGINT"), ("score", "Score", "BIGINT"),
        ("text", "Text", "TEXT"), ("creationdate", "CreationDate", "TEXT"),
        ("userid", "UserId", "BIGINT")]),
    "votes": ("Votes", [
        ("id", "Id", "BIGINT"), ("postid", "PostId", "BIGINT"),
        ("votetypeid", "VoteTypeId", "BIGINT"), ("userid", "UserId", "BIGINT"),
        ("creationdate", "CreationDate", "TEXT"), ("bountyamount", "BountyAmount", "BIGINT")]),
    "badges": ("Badges", [
        ("id", "Id", "BIGINT"), ("userid", "UserId", "BIGINT"), ("name", "Name", "TEXT"),
        ("date", "Date", "TEXT"), ("class", "Class", "BIGINT"),
        ("tagbased", "TagBased", "BIGINT")]),
    "tags": ("Tags", [
        ("id", "Id", "BIGINT"), ("tagname", "TagName", "TEXT"), ("count", "Count", "BIGINT"),
        ("excerptpostid", "ExcerptPostId", "BIGINT"), ("wikipostid", "WikiPostId", "BIGINT")]),
    "postlinks": ("PostLinks", [
        ("id", "Id", "BIGINT"), ("creationdate", "CreationDate", "TEXT"),
        ("postid", "PostId", "BIGINT"), ("relatedpostid", "RelatedPostId", "BIGINT"),
        ("linktypeid", "LinkTypeId", "BIGINT")]),
    "posthistory": ("PostHistory", [
        ("id", "Id", "BIGINT"), ("posthistorytypeid", "PostHistoryTypeId", "BIGINT"),
        ("postid", "PostId", "BIGINT"), ("revisionguid", "RevisionGUID", "TEXT"),
        ("creationdate", "CreationDate", "TEXT"), ("userid", "UserId", "BIGINT"),
        ("text", "Text", "TEXT"), ("comment", "Comment", "TEXT")]),
}

# The indexes the queries in superuser.sql look rows up by.
INDEXES = [("posts", "owneruserid"), ("posts", "parentid"), ("comments", "postid"),
           ("votes", "postid"), ("badges", "userid"), ("postlinks", "postid"),
           ("posthistory", "postid")]

ESCAPES = str.maketrans({"\\": "\\\\", "\t": "\\t", "\n": "\\n", "\r": "\\r"})


def field(value, kind):
    if value is None:
        return "\\N"
    if kind == "BIGINT" and value in ("True", "False"):
        return "1" if value == "True" else "0"
    return value.translate(ESCAPES)


def convert(xml_dir, out_dir, table):
    source, columns = TABLES[table]
    rows = 0
    with open(out_dir / f"{table}.tsv", "w", encoding="utf-8", newline="\n") as out:
        for _, element in ET.iterparse(xml_dir / f"{source}.xml", events=("end",)):
            if element.tag != "row":
                continue
            out.write("\t".join(field(element.get(attribute), kind)
                                for _, attribute, kind in columns))
            out.write("\n")
            element.clear()
            rows += 1
    return rows


def schema():
    lines = []
    for table, (_, columns) in TABLES.items():
        body = ", ".join(f"{name} {kind}{' PRIMARY KEY' if name == 'id' else ''}"
                         for name, _, kind in columns)
        lines.append(f"CREATE TABLE {table} ({body});")
    return "\n".join(lines) + "\n"


def indexes():
    return "".join(f"CREATE INDEX {table}_{column} ON {table} ({column});\n"
                   for table, column in INDEXES)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    xml_dir, out_dir = Path(sys.argv[1]), Path(sys.argv[2])
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "schema.sql").write_text(schema())
    (out_dir / "indexes.sql").write_text(indexes())
    for table in TABLES:
        print(f"{table}: {convert(xml_dir, out_dir, table):,} rows", flush=True)


if __name__ == "__main__":
    main()
