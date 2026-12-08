#!/usr/bin/env python3
"""Copy the local SQLite history into the hosted PostgreSQL database.

Rows keep their original id and received_at, so the dashboard shows the same
history it showed on the PC.

Usage:
    DATABASE_URL='postgresql://user:pass@host/db?sslmode=require' \\
        backend/venv/bin/python tools/migrate_sqlite_to_postgres.py

    # see how many rows would move, without writing anything
    backend/venv/bin/python tools/migrate_sqlite_to_postgres.py --dry-run

The destination must be reachable with psycopg2; install it in the venv first
if needed:  backend/venv/bin/pip install psycopg2-binary
"""
from __future__ import annotations

import argparse
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "backend"))

from sqlalchemy import create_engine, select, text  # noqa: E402
from sqlalchemy.orm import Session  # noqa: E402

from app.models import Measurement  # noqa: E402


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--source",
        default=str(ROOT / "backend" / "data" / "measurements.db"),
        help="SQLite file to read (default: backend/data/measurements.db)",
    )
    parser.add_argument("--dry-run", action="store_true", help="only count rows")
    args = parser.parse_args()

    if not Path(args.source).is_file():
        print(f"No SQLite file at {args.source}", file=sys.stderr)
        return 1

    table = Measurement.__table__
    source = create_engine(f"sqlite:///{args.source}")
    with Session(source) as session:
        rows = [
            dict(row._mapping) for row in session.execute(select(table).order_by(table.c.id))
        ]
    print(f"source rows: {len(rows)}")

    if args.dry_run:
        print("dry run — nothing written")
        return 0

    url = os.environ.get("DATABASE_URL", "").strip()
    if not url:
        print("DATABASE_URL is not set", file=sys.stderr)
        return 1
    if url.startswith("postgres://"):
        url = "postgresql://" + url[len("postgres://") :]

    destination = create_engine(url, pool_pre_ping=True)
    table.create(destination, checkfirst=True)

    with Session(destination) as session:
        existing = {row[0] for row in session.execute(select(table.c.id))}
        new_rows = [row for row in rows if row["id"] not in existing]
        if new_rows:
            session.execute(table.insert(), new_rows)
            session.commit()

    # Keep the Postgres identity sequence past the imported ids, otherwise the
    # first new measurement would collide with an imported primary key.
    with destination.begin() as conn:
        conn.execute(
            text(
                "SELECT setval(pg_get_serial_sequence('measurements', 'id'), "
                "COALESCE((SELECT MAX(id) FROM measurements), 1))"
            )
        )

    print(f"inserted {len(new_rows)} rows, skipped {len(rows) - len(new_rows)} already present")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
