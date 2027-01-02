#!/usr/bin/env python3
"""End-to-end plug-and-play test for the shared std/db SQL seam across
vendor/sqlite (sqlite.as_db) and std/db/postgres (postgres.conn_as_db).

Proves the exact same safe Dyn repository code (using `$1, $2, ...` params,
Value variants, row_by_name, query_one, ExecResult.rows_affected, and db.in_tx)
runs unmodified against both SQLite and PostgreSQL without #file(raw)."""

import os
import socket
import struct
import subprocess
import tempfile
import threading
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_DYN = ROOT / ("build/dyn-release.exe" if os.name == "nt" else "build/dyn-release")
DYN = str(Path(os.environ.get("DYN", DEFAULT_DYN)).resolve())


def pg_msg(tag: bytes, payload: bytes) -> bytes:
    return tag + struct.pack(">I", len(payload) + 4) + payload


def recv_exact(sock: socket.socket, n: int) -> bytes:
    out = bytearray()
    while len(out) < n:
        chunk = sock.recv(n - len(out))
        if not chunk:
            raise EOFError("short read")
        out.extend(chunk)
    return bytes(out)


def encode_row_desc(cols):
    # cols: list of (name, oid)
    buf = bytearray(struct.pack(">H", len(cols)))
    for name, oid in cols:
        buf.extend(name.encode() + b"\x00")
        buf.extend(struct.pack(">IhIhih", 0, 0, oid, -1, -1, 0))
    return pg_msg(b"T", bytes(buf))


def encode_data_row(fields):
    # fields: list of Optional[bytes]
    buf = bytearray(struct.pack(">H", len(fields)))
    for f in fields:
        if f is None:
            buf.extend(struct.pack(">i", -1))
        else:
            buf.extend(struct.pack(">I", len(f)))
            buf.extend(f)
    return pg_msg(b"D", bytes(buf))


def start_mock_pg_server():
    """Minimal Postgres v3 wire server handling simple + extended queries in-memory."""
    srv = socket.socket()
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    srv.listen(4)
    port = srv.getsockname()[1]
    stop = threading.Event()

    def serve():
        srv.settimeout(0.2)
        while not stop.is_set():
            try:
                conn, _ = srv.accept()
            except socket.timeout:
                continue
            except OSError:
                break
            try:
                conn.settimeout(5.0)
                # Startup message
                raw_len = recv_exact(conn, 4)
                slen = struct.unpack(">I", raw_len)[0]
                _ = recv_exact(conn, slen - 4)
                conn.sendall(
                    pg_msg(b"R", struct.pack(">I", 0))
                    + pg_msg(b"K", struct.pack(">II", 1, 2))
                    + pg_msg(b"Z", b"I")
                )

                # In-memory table state for the mock session
                committed = []
                working = []
                in_tx = False
                last_sql = ""
                last_params = []

                def exec_sql(sql: str, params):
                    nonlocal committed, working, in_tx
                    s = sql.strip().upper()
                    if s == "BEGIN":
                        in_tx = True
                        working = [dict(r) for r in committed]
                        return b"", b"BEGIN"
                    if s == "COMMIT":
                        in_tx = False
                        committed = [dict(r) for r in working]
                        return b"", b"COMMIT"
                    if s == "ROLLBACK":
                        in_tx = False
                        working = [dict(r) for r in committed]
                        return b"", b"ROLLBACK"
                    store = working if in_tx else committed
                    if s.startswith("CREATE TABLE"):
                        return b"", b"CREATE TABLE"
                    if s.startswith("INSERT INTO ITEMS"):
                        row = {
                            "id": int(params[0]),
                            "name": params[1],
                            "score": float(params[2]),
                            "active": params[3] in ("true", "t", "1"),
                            "note": params[4],
                            "payload": params[5],
                        }
                        store.append(row)
                        if not in_tx:
                            working = [dict(r) for r in committed]
                        return b"", b"INSERT 0 1"
                    if s.startswith("SELECT ID, NAME, SCORE, ACTIVE, NOTE, PAYLOAD FROM ITEMS WHERE ID ="):
                        target = int(params[0])
                        matches = [r for r in store if r["id"] == target]
                        out = encode_row_desc([
                            ("id", 20),       # int8
                            ("name", 25),     # text
                            ("score", 701),   # float8
                            ("active", 16),   # bool
                            ("note", 25),     # text (nullable)
                            ("payload", 17),  # bytea
                        ])
                        for r in matches:
                            out += encode_data_row([
                                str(r["id"]).encode(),
                                r["name"].encode(),
                                repr(r["score"]).encode(),
                                b"t" if r["active"] else b"f",
                                None if r["note"] is None else r["note"].encode(),
                                None if r["payload"] is None else r["payload"].encode(),
                            ])
                        return out, f"SELECT {len(matches)}".encode()
                    if s.startswith("SELECT COUNT(*)"):
                        out = encode_row_desc([("cnt", 20)])
                        out += encode_data_row([str(len(store)).encode()])
                        return out, b"SELECT 1"
                    return b"", b"OK"

                while True:
                    hdr = conn.recv(5)
                    if len(hdr) < 5:
                        break
                    tag = hdr[:1]
                    mlen = struct.unpack(">I", hdr[1:])[0]
                    body = recv_exact(conn, mlen - 4)
                    if tag == b"X":
                        break
                    elif tag == b"Q":
                        sql = body.rstrip(b"\x00").decode()
                        rows_wire, ctag = exec_sql(sql, [])
                        status = b"T" if in_tx else b"I"
                        conn.sendall(rows_wire + pg_msg(b"C", ctag + b"\x00") + pg_msg(b"Z", status))
                    elif tag == b"P":
                        # Parse: stmt_name\0 query\0 num_oids...
                        parts = body.split(b"\x00", 2)
                        last_sql = parts[1].decode()
                    elif tag == b"B":
                        # Bind: portal\0 stmt\0 n_fmts ... n_params [len val]...
                        idx = body.index(b"\x00") + 1
                        idx = body.index(b"\x00", idx) + 1
                        n_fmts = struct.unpack(">H", body[idx:idx + 2])[0]
                        idx += 2 + n_fmts * 2
                        n_params = struct.unpack(">H", body[idx:idx + 2])[0]
                        idx += 2
                        last_params = []
                        for _ in range(n_params):
                            plen = struct.unpack(">i", body[idx:idx + 4])[0]
                            idx += 4
                            if plen < 0:
                                last_params.append(None)
                            else:
                                last_params.append(body[idx:idx + plen].decode())
                                idx += plen
                    elif tag == b"S":
                        rows_wire, ctag = exec_sql(last_sql, last_params)
                        status = b"T" if in_tx else b"I"
                        conn.sendall(
                            pg_msg(b"1", b"")
                            + pg_msg(b"2", b"")
                            + rows_wire
                            + pg_msg(b"C", ctag + b"\x00")
                            + pg_msg(b"Z", status)
                        )
            except Exception:
                pass
            finally:
                try:
                    conn.close()
                except Exception:
                    pass
        srv.close()

    t = threading.Thread(target=serve, daemon=True)
    t.start()
    return port, stop, t


DYN_PROGRAM = r'''use bytes "core/bytes"
use io "core/io"
use mem "core/mem"
use strings "core/strings"
use console "std/console"
use process "std/process"
use db "std/db"
use postgres "std/db/postgres"
use sqlite "vendor/sqlite"

fn check(ok: bool, msg: str) {
  if !ok { #panic(msg) }
}

struct TxArgs {
  should_fail: bool,
  id: i64,
}

fn tx_insert_item(conn: db.Conn, args: *TxArgs) !io.IoErr {
  blob_data: [3]u8 = [0xde, 0xad, 0xbe]
  params: [6]db.Value = [
    .Int(args.id),
    .Text("tx-item"),
    .Float(9.5),
    .Bool(false),
    .Text("in-tx"),
    .Blob(blob_data[..]),
  ]
  res := try db.exec(conn, "INSERT INTO items (id, name, score, active, note, payload) VALUES ($1, $2, $3, $4, $5, $6)", params[..])
  check(res.rows_affected == 1, "tx insert rows_affected")
  if args.should_fail {
    fail .PermissionDenied
  }
}

// Completely driver-agnostic repository test: runs identically on SQLite AND Postgres!
fn run_repository_suite(conn: db.Conn, expected_driver: str) {
  check(db.driver_name(conn) == expected_driver, "driver name")

  _ = db.exec_simple(conn, "CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT, score REAL, active INTEGER, note TEXT, payload BLOB)") catch { #panic("create table") }

  raw_blob: [4]u8 = [0x01, 0x23, 0xab, 0xff]
  insert_params: [6]db.Value = [
    .Int(42),
    .Text("dyn-widget"),
    .Float(3.25),
    .Bool(true),
    .Null,
    .Blob(raw_blob[..]),
  ]
  ins := db.exec(conn, "INSERT INTO items (id, name, score, active, note, payload) VALUES ($1, $2, $3, $4, $5, $6)", insert_params[..]) catch { #panic("insert") }
  check(ins.rows_affected == 1, "insert rows_affected")

  region q {
    sel_params: [1]db.Value = [.Int(42)]
    rows := db.query(conn, "SELECT id, name, score, active, note, payload FROM items WHERE id = $1", sel_params[..]) catch { #panic("select") }
    check(rows.columns.len == 6 && rows.rows.len == 1, "select shape")

    id_v := db.as_i64(db.row_by_name(&rows, 0, "id") catch { #panic("by_name id") }) catch { #panic("as_i64 id") }
    name_v := db.as_str(db.row_by_name(&rows, 0, "name") catch { #panic("by_name name") }) catch { #panic("as_str name") }
    score_v := db.as_f64(db.row_by_name(&rows, 0, "score") catch { #panic("by_name score") }) catch { #panic("as_f64 score") }
    active_v := db.as_bool(db.row_by_name(&rows, 0, "active") catch { #panic("by_name active") }) catch { #panic("as_bool active") }
    note_v := db.row_by_name(&rows, 0, "note") catch { #panic("by_name note") }
    blob_v := db.as_blob(db.row_by_name(&rows, 0, "payload") catch { #panic("by_name payload") }) catch { #panic("as_blob payload") }

    check(id_v == 42, "id == 42")
    check(name_v == "dyn-widget", "name == dyn-widget")
    check(score_v > 3.24 && score_v < 3.26, "score == 3.25")
    check(active_v, "active == true")
    check(db.is_null(note_v), "note is NULL")
    check(bytes.equal(blob_v, raw_blob[..]), "blob roundtrip")

    // query_one returns NotFound for missing key
    missing_params: [1]db.Value = [.Int(999)]
    not_found := false
    _ = db.query_one(conn, "SELECT id, name, score, active, note, payload FROM items WHERE id = $1", missing_params[..]) catch err {
      check(err == .NotFound, "query_one missing must be NotFound")
      not_found = true
    }
    check(not_found, "missing row should fail NotFound")
  }

  // Transaction rollback leaves count unchanged
  rollback_args := TxArgs{ should_fail: true, id: 100 }
  rolled_back := false
  db.in_tx(conn, &rollback_args, tx_insert_item) catch err {
    check(err == .PermissionDenied, "tx rollback propagates error")
    rolled_back = true
  }
  check(rolled_back, "tx should have rolled back")

  region q_after_rb {
    cnt_rows := db.query_simple(conn, "SELECT COUNT(*) AS cnt FROM items") catch { #panic("count after rollback") }
    cnt := db.row_i64(&cnt_rows.rows[0], 0) catch { #panic("count i64") }
    check(cnt == 1, "count after rollback == 1")
  }

  // Transaction commit persists row
  commit_args := TxArgs{ should_fail: false, id: 101 }
  db.in_tx(conn, &commit_args, tx_insert_item) catch { #panic("tx commit") }

  region q_after_commit {
    cnt_rows := db.query_simple(conn, "SELECT COUNT(*) AS cnt FROM items") catch { #panic("count after commit") }
    cnt := db.row_i64(&cnt_rows.rows[0], 0) catch { #panic("count i64 2") }
    check(cnt == 2, "count after commit == 2")
  }
}

fn main() {
  prog := process.start()
  region top {
    pg_port := mem.clone(prog.args[1])

    // 1. Run shared suite against vendor/sqlite
    sq := sqlite.open_str(":memory:") catch { #panic("sqlite open") }
    defer sqlite.close(sq)
    run_repository_suite(sqlite.as_db(&sq), "sqlite")

    // 2. Run the EXACT SAME suite against std/db/postgres
    pg_addr := strings.format("127.0.0.1:{}", pg_port)
    pg := postgres.connect(postgres.ConnectConfig{
      address: pg_addr,
      user: "dyn",
      database: "testdb",
    }) catch { #panic("pg connect") }
    defer postgres.close(pg)
    run_repository_suite(postgres.conn_as_db(pg), "postgres")

    console.println("DB_SEAM_OK")
  }
}
'''


def main():
    pg_port, stop_pg, t_pg = start_mock_pg_server()
    try:
        with tempfile.TemporaryDirectory(prefix="dyn-db-seam-") as td:
            work = Path(td)
            proj = work / "app"
            proj.mkdir()
            (proj / "main.dyn").write_text(DYN_PROGRAM)
            for mode in ("debug", "release"):
                suffix = ".exe" if os.name == "nt" else ""
                binary = work / f"app-{mode}{suffix}"
                cmd = [DYN, "build", str(proj), "--no-cache", "--quiet", "--output", str(binary)]
                if mode == "release":
                    cmd.append("--release")
                built = subprocess.run(cmd, env={**os.environ, "DYN_SDK": str(ROOT)},
                                       capture_output=True, text=True, timeout=120)
                assert built.returncode == 0, f"build ({mode}) failed:\n{built.stdout}\n{built.stderr}"
                res = subprocess.run([str(binary), str(pg_port)],
                                     capture_output=True, text=True, timeout=30)
                assert res.returncode == 0, f"run ({mode}) failed:\n{res.stdout}\n{res.stderr}"
                assert "DB_SEAM_OK" in res.stdout, res.stdout
    finally:
        stop_pg.set()
        t_pg.join(timeout=2)
    print("PASS db-seam: identical std/db repository code verified on vendor/sqlite and std/db/postgres in debug + release")


if __name__ == "__main__":
    main()
