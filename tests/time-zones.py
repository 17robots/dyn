#!/usr/bin/env python3
"""std/time calendar conversion and std/time/zone against Python datetime and zoneinfo."""
from datetime import datetime, timedelta, timezone
import os
from pathlib import Path
import random
import shutil
import subprocess
import sys
import tempfile
import zoneinfo
import private_display  # hides the desktop display; see tests/private_display.py

ROOT = Path(__file__).resolve().parents[1]
DYN = str(Path(os.environ.get('DYN', ROOT / 'build/dyn-release')).resolve())
ZONES = ['Europe/Berlin', 'America/New_York', 'Australia/Sydney', 'Asia/Kolkata', 'America/St_Johns',
         'Pacific/Chatham', 'Africa/Casablanca', 'UTC', 'America/Sao_Paulo', 'Europe/London', 'Asia/Tokyo',
         'Antarctica/Troll', 'Pacific/Apia', 'Europe/Dublin', 'America/Santiago']
rng = random.Random(1999)
# 1902 through 2200, past the last transition so footer rules are exercised.
instants = [rng.randrange(-2145916800, 7258118400) for _ in range(400)]
instants += [1711846800 + d for d in (-1, 0, 1, 3599, 3600)] + [1729990800 + d for d in (-1, 0, 1)]
calendar_days = [rng.randrange(-800000, 800000) for _ in range(300)] + [0, -1, 59, 60, -719468, 2932896]
if not Path('/usr/share/zoneinfo/Europe/Berlin').exists():
    print('SKIP time zones: no zoneinfo database')
    raise SystemExit(0)
lines = ['use time "std/time"', 'use zone "std/time/zone"', 'use "std/console"', '',
         f'const instants: [{len(instants)}]i64 = [{", ".join(map(str, instants))}]',
         f'const days: [{len(calendar_days)}]i64 = [{", ".join(map(str, calendar_days))}]', '',
         'fn posix_fails(text: str) bool in region {', '  _ = zone.parse_posix(text) catch { return true }', '  return false', '}', '', 'fn main() {', '  region {',
         '  for day in days {', '    date := time.civil_from_days(day)',
         '    console.println("day {} {} {} {} {} {}", day, date.year, date.month, date.day, time.days_from_civil(date.year, date.month, date.day), #cast(u8, time.weekday(&date)))',
         '  }']
for index, name in enumerate(ZONES):
    lines += [f'  loaded{index} := zone.load("{name}") catch {{ #panic("load") }}',
              '  for seconds in instants {',
              f'    shown := zone.local(&loaded{index}, time.Instant{{ seconds: seconds }})',
              f'    back := zone.instant_of_local(&loaded{index}, &shown.value)',
              f'    console.println("{name} {{}} {{}} {{}} {{}} {{}}-{{}}-{{}} {{}}:{{}}:{{}} {{}}", seconds, shown.offset, shown.dst, shown.abbreviation, shown.value.year, shown.value.month, shown.value.day, shown.value.hour, shown.value.minute, shown.value.second, back.seconds)',
              '  }']
lines += ['  posix := zone.parse_posix("CET-1CEST,M3.5.0,M10.5.0/3") catch { #panic("posix") }',
          '  for seconds in instants {', '    shown := zone.local(&posix, time.Instant{ seconds: seconds })',
          '    console.println("posix {} {} {}", seconds, shown.offset, shown.abbreviation)', '  }',
          '  if !posix_fails("CET-1CEST,M13.5.0") {', '    #panic("bad posix")', '  }',
          '  for seconds in instants {', '    region {', '      shown := zone.local(&loaded0, time.Instant{ seconds: seconds })',
          '      console.println("format {} {} {}", seconds, zone.format("%Y-%m-%d %H:%M:%S %j %a %A %b %B %Z %z %%", &shown), zone.format_rfc3339(&shown))', '    }', '  }',
          '  bad_format := zone.local(&loaded0, time.Instant{})', '  if zone.format("%Q", &bad_format).len != 0 {', '    #panic("bad format")', '  }',
          '  system := zone.system() catch { #panic("system") }',
          '  console.println("system {}", system.name)', '  }', '}']


def expected():
    out = []
    epoch = datetime(1970, 1, 1)
    for day in calendar_days:
        date = (epoch + timedelta(days=day)).date() if -719162 <= day <= 2932896 else None
        if date is None:
            continue
        out.append(f'day {day} {date.year} {date.month} {date.day} {day} {(date.weekday() + 1) % 7}')
    for name in ZONES:
        info = zoneinfo.ZoneInfo(name)
        for seconds in instants:
            moment = datetime.fromtimestamp(seconds, timezone.utc).astimezone(info)
            offset = int(moment.utcoffset().total_seconds())
            dst = 'true' if moment.dst() else 'false'
            # Dyn maps a local time back with the earlier offset; Python fold=0 does the same.
            naive = moment.replace(tzinfo=None)
            back = int(naive.replace(tzinfo=info, fold=0).timestamp())
            out.append(f'{name} {seconds} {offset} {dst} {moment.tzname()} {moment.year}-{moment.month}-{moment.day} '
                       f'{moment.hour}:{moment.minute}:{moment.second} {back}')
    berlin = zoneinfo.ZoneInfo('Europe/Berlin')
    for seconds in instants:
        moment = datetime.fromtimestamp(seconds, timezone.utc).astimezone(berlin)
        if moment.year >= 1997:
            out.append(f'posix {seconds} {int(moment.utcoffset().total_seconds())} {moment.tzname()}')
    for seconds in instants:
        moment = datetime.fromtimestamp(seconds, timezone.utc).astimezone(berlin)
        if 1 <= moment.year <= 9999:
            text = moment.strftime('%Y-%m-%d %H:%M:%S %j %a %A %b %B %Z %z %%')
            out.append(f'format {seconds} {text} {moment.replace(microsecond=0).isoformat()}')
    return out


with tempfile.TemporaryDirectory(prefix='dyn-time-zones-') as directory:
    project = Path(directory)
    (project / 'main.dyn').write_text('\n'.join(lines) + '\n')
    output = project / 'program'
    subprocess.run([DYN, 'build', str(project), '--no-cache', '--quiet', '--output', str(output)], check=True, timeout=300)
    got = subprocess.run([str(output)], check=True, capture_output=True, text=True, timeout=60).stdout.splitlines()
    want = expected()
    actual = {line for line in got}
    missing = [line for line in want if line not in actual]
    # Python's datetime has no dates outside years 1-9999; Dyn prints them anyway.
    assert not missing, missing[:8]
    system = [line for line in got if line.startswith('system ')]
    assert system and system[0] != 'system ', got[-1]

    # Unix zone cache regression checks: independent cloned-Zone mutability,
    # >32-slot LRU eviction, TZ=":" InvalidInput, POSIX TZ caching, and
    # TZ=/abs/path metadata invalidation.
    extra_zones = [
        'UTC', 'Europe/London', 'Europe/Berlin', 'Europe/Paris', 'Europe/Madrid', 'Europe/Rome',
        'Europe/Dublin', 'Europe/Stockholm', 'Europe/Warsaw', 'Europe/Athens', 'Europe/Zurich',
        'Europe/Vienna', 'Europe/Prague', 'Europe/Brussels', 'Europe/Amsterdam', 'Europe/Lisbon',
        'America/New_York', 'America/Chicago', 'America/Denver', 'America/Los_Angeles',
        'America/Toronto', 'America/Vancouver', 'America/Sao_Paulo', 'America/Santiago',
        'America/Bogota', 'America/Lima', 'America/Mexico_City', 'America/St_Johns',
        'Asia/Tokyo', 'Asia/Seoul', 'Asia/Shanghai', 'Asia/Singapore', 'Asia/Kolkata',
        'Asia/Dubai', 'Asia/Bangkok', 'Asia/Hong_Kong', 'Australia/Sydney',
        'Australia/Melbourne', 'Pacific/Auckland', 'Africa/Cairo',
    ]
    available_extra = [name for name in extra_zones if (Path('/usr/share/zoneinfo') / name).is_file()]
    assert len(available_extra) > 32, f'expected >32 zoneinfo entries, found {len(available_extra)}'
    cache_dir = project / 'cache_check'
    cache_dir.mkdir()
    tz_file = cache_dir / 'custom.tzif'
    shutil.copyfile('/usr/share/zoneinfo/Europe/Berlin', tz_file)
    zone_array = ', '.join(f'"{name}"' for name in available_extra)
    (cache_dir / 'main.dyn').write_text(f'''use fs "std/fs"
use time "std/time"
use zone "std/time/zone"

const EVICT_ZONES: [{len(available_extra)}]str = [{zone_array}]

fn system_invalid() bool in region {{
  _ = zone.system() catch err {{
    case err {{
      .InvalidInput => {{ return true }}
      _ => {{ return false }}
    }}
  }}
  return false
}}

fn main() {{
  region {{
    // 1. Independent mutability of cloned Zone slices.
    a := zone.load("America/New_York") catch {{ #panic("load a") }}
    b := zone.load("America/New_York") catch {{ #panic("load b") }}
    if a.transitions.len == 0 || a.transition_types.len == 0 || a.types.len == 0 {{
      #panic("empty ny")
    }}
    orig_tr := a.transitions[0]
    orig_tt := a.transition_types[0]
    orig_off := a.types[0].offset
    a.transitions[0] = orig_tr + 12345
    a.transition_types[0] = 255
    a.types[0].offset = orig_off + 9999
    if b.transitions[0] != orig_tr || b.transition_types[0] != orig_tt || b.types[0].offset != orig_off {{
      #panic("sibling clone mutated")
    }}
    c := zone.load("America/New_York") catch {{ #panic("load c") }}
    if c.transitions[0] != orig_tr || c.transition_types[0] != orig_tt || c.types[0].offset != orig_off {{
      #panic("cache entry mutated")
    }}

    // 2. >32-zone eviction across multiple rounds without leaking or corrupting slots.
    for round in 0..3 {{
      for name in EVICT_ZONES {{
        region {{
          loaded := zone.load(name) catch {{ #panic("evict load") }}
          if loaded.name != name {{ #panic("evict name") }}
        }}
      }}
    }}

    // 3. TZ=/abs/path cache hit followed by file replacement invalidation.
    // Check TZ=":" when TZ_MODE=colon, POSIX when TZ_MODE=posix, file when TZ_MODE=file.
    first_sys := zone.system() catch {{ #panic("sys 1") }}
    second_sys := zone.system() catch {{ #panic("sys 2") }}
    if first_sys.name != second_sys.name {{ #panic("sys name mismatch") }}
    if first_sys.name == "{tz_file}" {{
      t := time.Instant{{ seconds: 1704067200 }}
      if zone.local(&first_sys, t).offset != 3600 {{ #panic("expected berlin offset") }}
      tokyo := fs.read_all("/usr/share/zoneinfo/Asia/Tokyo", 1048576) catch {{ #panic("read tokyo") }}
      fs.write_all("{tz_file}", tokyo) catch {{ #panic("write tokyo") }}
      updated := zone.system() catch {{ #panic("sys updated") }}
      if zone.local(&updated, t).offset != 32400 {{ #panic("expected tokyo offset after file change") }}
    }} else if first_sys.name == "CET-1CEST,M3.5.0,M10.5.0/3" {{
      t := time.Instant{{ seconds: 1704067200 }}
      if zone.local(&second_sys, t).offset != 3600 {{ #panic("expected cet posix offset") }}
    }}
  }}
}}
''')
    cache_bin = cache_dir / 'cache_check'
    subprocess.run([DYN, 'build', str(cache_dir), '--no-cache', '--quiet', '--output', str(cache_bin)], check=True, timeout=300)
    base_env = dict(os.environ)
    base_env.pop('TZ', None)
    subprocess.run([str(cache_bin)], check=True, env=base_env, timeout=60)
    posix_env = dict(base_env, TZ='CET-1CEST,M3.5.0,M10.5.0/3')
    subprocess.run([str(cache_bin)], check=True, env=posix_env, timeout=60)
    file_env = dict(base_env, TZ=str(tz_file))
    subprocess.run([str(cache_bin)], check=True, env=file_env, timeout=60)

    colon_dir = project / 'colon_check'
    colon_dir.mkdir()
    (colon_dir / 'main.dyn').write_text('''use zone "std/time/zone"

fn main() {
  region {
    _ = zone.system() catch err {
      case err {
        .InvalidInput => { return }
        _ => { #panic("wrong error for TZ=:") }
      }
    }
    #panic("expected InvalidInput for TZ=:")
  }
}
''')
    colon_bin = colon_dir / 'colon_check'
    subprocess.run([DYN, 'build', str(colon_dir), '--no-cache', '--quiet', '--output', str(colon_bin)], check=True, timeout=300)
    subprocess.run([str(colon_bin)], check=True, env=dict(base_env, TZ=':'), timeout=60)

    for target in ('aarch64-macos', 'x86_64-windows', 'aarch64-windows'):
        subprocess.run([DYN, 'build', str(project), '--no-cache', '--quiet', '--target', target, '--output', str(project / target)], check=True, timeout=300)
    if shutil.which('wine'):
        # Windows has no zoneinfo database: load fails, the system zone works.
        windows = project / 'windows'
        windows.mkdir()
        (windows / 'main.dyn').write_text('''use zone "std/time/zone"

fn load_unsupported(name: str) bool in region {
  _ = zone.load(name) catch err {
    case err {
      .Unsupported => { return true }
      _ => { return false }
    }
  }
  return false
}

fn main() {
  region {
    if !load_unsupported("Europe/Berlin") {
      #panic("windows load")
    }
    system := zone.system() catch { #panic("windows system") }
    if system.name.len == 0 || system.standard.abbreviation.len == 0 {
      #panic("windows system")
    }
  }
}
''')
        subprocess.run([DYN, 'build', str(windows), '--no-cache', '--quiet', '--target', 'x86_64-windows', '--output', str(windows / 'program.exe')], check=True, timeout=300)
        subprocess.run(['wine', str(windows / 'program.exe')], check=True, capture_output=True, timeout=120)
print(f'PASS time zones: calendar days, {len(ZONES)} zones x {len(instants)} instants against zoneinfo, POSIX rules, strftime and RFC 3339 formatting, system zone (Linux and Windows)')
