#!/usr/bin/env python3
"""Tests compile-time #for/#meta struct row decoding in std/db/postgres and vendor/sqlite."""
import os
import pathlib
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[1]
DYN = os.environ.get('DYN', str(ROOT / 'build/dyn-release'))
ENV = {**os.environ, 'DYN_SDK': str(ROOT)}

SRC = r'''
use "core/panic"
use "std/console"
use pg "std/db/postgres"
use "vendor/sqlite"

enum Status {
  Active,
  Banned,
}

struct Account {
  id: i64 #meta(pg.Col{ name: "acct_id" }, sqlite.Col{ name: "acct_id" }),
  name: str,
  status: Status,
  level: i32 = 1,
  scratch: fn() #meta(pg.Skip, sqlite.Skip),
}

fn main() {
  region {
    // 1. Postgres decode_rows<Account> with Col, Skip, plain enum, and NULL default
    cols: [4]pg.Column = [
      pg.Column{ name: "acct_id" },
      pg.Column{ name: "name" },
      pg.Column{ name: "status" },
      pg.Column{ name: "level" },
    ]
    r0_fields: [4]pg.Field = [
      pg.Field{ value: "101" },
      pg.Field{ value: "Ada" },
      pg.Field{ value: "Active" },
      pg.Field{ value: "9" },
    ]
    r1_fields: [4]pg.Field = [
      pg.Field{ value: "102" },
      pg.Field{ value: "Bob" },
      pg.Field{ value: "Banned" },
      pg.Field{ is_null: true },
    ]
    rows: [2]pg.Row = [
      pg.Row{ fields: r0_fields[..] },
      pg.Row{ fields: r1_fields[..] },
    ]
    res := pg.QueryResult{ columns: cols[..], rows: rows[..] }
    accts := pg.decode_rows<Account>(&res) catch { #panic("pg decode") }
    panic.assert(accts.len == 2, "pg len")
    panic.assert(accts[0].id == 101 && accts[0].name == "Ada" && accts[0].status == .Active && accts[0].level == 9, "pg row 0")
    panic.assert(accts[1].id == 102 && accts[1].name == "Bob" && accts[1].status == .Banned && accts[1].level == 1, "pg row 1 default")

    // 2. SQLite scan_row / query_all with Col, Skip, plain enum, and NULL default
    db := sqlite.open(":memory:") catch { #panic("sqlite open") }
    defer sqlite.close(db)
    sqlite.execute(db, "CREATE TABLE accounts(acct_id INTEGER, name TEXT, status TEXT, level INTEGER)") catch { #panic("create") }
    sqlite.execute(db, "INSERT INTO accounts VALUES(101, 'Ada', 'Active', 9)") catch { #panic("ins 1") }
    sqlite.execute(db, "INSERT INTO accounts VALUES(102, 'Bob', 'Banned', NULL)") catch { #panic("ins 2") }
    prep := sqlite.prepare(db, "SELECT acct_id, name, status, level FROM accounts ORDER BY acct_id") catch { #panic("prep") }
    stmt := prep.statement
    defer sqlite.finalize(&stmt)
    s_accts := sqlite.query_all<Account>(&stmt) catch { #panic("sqlite query_all") }
    panic.assert(s_accts.len == 2, "sqlite len")
    panic.assert(s_accts[0].id == 101 && s_accts[0].name == "Ada" && s_accts[0].status == .Active && s_accts[0].level == 9, "sqlite row 0")
    panic.assert(s_accts[1].id == 102 && s_accts[1].name == "Bob" && s_accts[1].status == .Banned && s_accts[1].level == 1, "sqlite row 1 default")

    console.println("db comptime decode ok")
  }
}
'''


def main():
    with tempfile.TemporaryDirectory(prefix='dyn-db-comptime-') as d:
        proj = pathlib.Path(d) / 'app'
        proj.mkdir()
        (proj / 'main.dyn').write_text(SRC)
        for mode in ('--debug', '--release'):
            out = pathlib.Path(d) / f'prog{mode}'
            subprocess.run(
                [DYN, 'build', str(proj), mode, '--no-cache', '--quiet', '--output', str(out)],
                env=ENV, check=True,
            )
            res = subprocess.run([str(out)], env=ENV, capture_output=True, text=True, check=True)
            assert 'db comptime decode ok' in res.stdout, res.stdout
    print('PASS postgres & sqlite comptime #for/#meta row decoding (debug/release)')


if __name__ == '__main__':
    main()
