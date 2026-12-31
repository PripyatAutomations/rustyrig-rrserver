#!/usr/bin/env python3
"""Guard high-volume server SQL statement tracing against INFO log floods."""
from pathlib import Path

root = Path(__file__).resolve().parents[2]
s = (root / "rrserver/database.c").read_text()
assert 'cfg_get_bool("debug.db.show-sql", false)' in s
assert 'Log(LOG_DEBUG, "db.debug", "Server SQL: %s", sql);' in s
assert 'Log(LOG_INFO, "debug.db", "Server SQL: %s", sql);' not in s
print("server SQL trace severity: PASS")
