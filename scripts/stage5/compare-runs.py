#!/usr/bin/env python3
"""Reads --perf-csv logs and their -run.txt files (bifrost_runinfo.c).

compare-runs.py phases RUN-frames.csv            startup, movie and gameplay apart, stalls listed
compare-runs.py compare FROM TO A.csv B.csv ...  the same frames of several runs; refuses runs whose
                                                 game state differs (frame, game time, primitives, vertices)
"""
import csv, os, sys

STALL = 250.0  # ms: a frame this long is a stall, reported apart from sustained speed

def load(path):
    rows = [{k: float(v) if v else None for k, v in r.items()} for r in csv.DictReader(open(path)) if None not in r.values()]  # a killed run ends in half a row
    info, sect = {}, ''
    p = path[:-4] + '-run.txt'
    if os.path.exists(p):
        for l in open(p, errors='replace'):
            l = l.rstrip('\n')
            if l.startswith('['): sect = l.strip('[]') + '.'
            elif '=' in l: k, v = l.split('=', 1); info[sect + k] = v
    return rows, info

def pct(v, p):
    v = sorted(v)
    return v[min(len(v) - 1, max(0, int(-(-len(v) * p // 100)) - 1))] if v else 0

def line(name, rows, prev):
    """rows are consecutive; prev is the row before them"""
    if not rows: return f'{name}: no frames'
    h = [r['host_frame_ms'] for r in rows]
    game = rows[-1]['virtual_ms'] - prev['virtual_ms']
    real = sum(h)
    u = rows[-1]['underruns'] - prev['underruns'] if 'underruns' in rows[-1] else float('nan')
    return (f'{name}: {len(rows)} frames, {real/1000:.1f} s real, {game/1000:.1f} s game, speed {100*game/real:.0f}%, {1000*len(h)/real:.1f} fps, '
            f'frame ms avg {real/len(h):.1f} p50 {pct(h,50):.1f} p95 {pct(h,95):.1f} p99 {pct(h,99):.1f} max {max(h):.0f}, audio underruns {u:.0f}')

def sustained(name, rows, allrows):
    """the same without the stalls, summed over the runs of frames between them"""
    ok = [(r, allrows[i - 1]) for i, r in rows if r['host_frame_ms'] < STALL and i > 0]
    if not ok: return f'{name}: no frames'
    h = [r['host_frame_ms'] for r, _ in ok]; real = sum(h); game = sum(r['virtual_ms'] - p['virtual_ms'] for r, p in ok)
    u = sum(r['underruns'] - p['underruns'] for r, p in ok) if 'underruns' in ok[0][0] else float('nan')
    return (f'{name}: {len(h)} frames, speed {100*game/real:.0f}%, {1000*len(h)/real:.1f} fps, frame ms avg {real/len(h):.1f} p50 {pct(h,50):.1f} '
            f'p95 {pct(h,95):.1f} p99 {pct(h,99):.1f}, audio underruns {u:.0f}')

def ident(path, info):
    return f"{path}: exe {info.get('exe_sha256','?')[:12]} input {info.get('input_sha256','?')[:12]}"

def phases(path):
    rows, info = load(path)
    print(ident(path, info)); print('  in effect: ' + ' '.join(f'{k[10:]}={v}' for k, v in info.items() if k.startswith('in effect.')))
    pic = [r.get('movie_pictures') or 0 for r in rows]
    movie = [i for i in range(1, len(rows)) if pic[i] > pic[i - 1]]
    a, b = (movie[0], movie[-1] + 1) if movie else (len(rows), len(rows))
    print(line('startup and menus', rows[1:a], rows[0]))
    if movie:
        print(line('movie', rows[a:b], rows[a - 1]))
        if b < len(rows): print(line('after the movie, all', rows[b:], rows[b - 1]))
        print(sustained('after the movie, without stalls', [(i, rows[i]) for i in range(b, len(rows))], rows))
    print(f'stalls (frames of {STALL:.0f} ms and more):')
    for i in range(1, len(rows)):
        r, p = rows[i], rows[i - 1]
        if r['host_frame_ms'] >= STALL:
            ids = f"lists {p['last_list']+1:.0f}-{r['last_list']:.0f}" if r.get('last_list') and p.get('last_list') else ''
            print(f"  frame {r['frame']:.0f} at {r['virtual_ms']/1000:.2f} s game: {r['host_frame_ms']:.0f} ms, drawing lists {r['ge_ms'] or 0:.0f} ms, waiting for drawing {r['present_ms']:.0f} ms, disc {r['io_ms']:.0f} ms, {ids} {r['prims'] or 0:.0f} prims")

def compare(a, b, paths):
    runs = [load(p) for p in paths]
    base = None; bad = 0
    for p, (rows, info) in zip(paths, runs):
        seg = [r for r in rows if a <= r['frame'] <= b]
        if len(seg) != b - a + 1: print(f'{p}: has {len(seg)} of the {b-a+1} frames'); bad = 1; continue
        key = [(r['frame'], r['virtual_ms'], r['prims'], r['verts']) for r in seg]
        if base is None: base, base_in = key, info.get('input_sha256')
        if info.get('input_sha256') != base_in: print(f'{p}: another input file'); bad = 1
        d = next((i for i, (x, y) in enumerate(zip(key, base)) if x != y), None)
        if d is not None: print(f'{p}: game state differs from frame {key[d][0]:.0f} on ({key[d][1:]} against {base[d][1:]})'); bad = 1
    if bad: sys.exit('not comparable')
    eff = [{k: v for k, v in i.items() if k.startswith('in effect.') or k == 'exe_sha256'} for _, i in runs]
    for k in sorted(set().union(*eff)):
        if len({e.get(k) for e in eff}) > 1: print(f"  differs: {k.replace('in effect.','')}: " + ' | '.join(str(e.get(k))[:12] for e in eff))
    print(f'same input, same game state in frames {a}-{b}')
    for p, (rows, info) in zip(paths, runs):
        i = next(i for i, r in enumerate(rows) if r['frame'] == a)
        print(line(os.path.basename(p), rows[i:i + b - a + 1], rows[i - 1]), f"| drawing lists {sum(r['ge_ms'] for r in rows[i:i+b-a+1])/(b-a+1):.1f} ms | end temp {info.get('conditions.temperature_end','?')}")

if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == 'phases': phases(sys.argv[2])
    elif len(sys.argv) >= 6 and sys.argv[1] == 'compare': compare(int(sys.argv[2]), int(sys.argv[3]), sys.argv[4:])
    else: sys.exit(__doc__)
