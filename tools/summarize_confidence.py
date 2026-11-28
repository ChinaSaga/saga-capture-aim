"""Summarize calibrate_confidence output; never select production values from an incomplete run.

Full-image equivalent thresholds and native-crop runtime thresholds answer
different questions. Precision/recall here are fixed-confidence IoU50 metrics,
not mAP. The check split is a filename-hash split, not a separate video/source.
"""
import argparse
import collections
import csv
import hashlib
import json
from pathlib import Path


def metrics(gt, tp, fp):
    return dict(gt=gt, tp=tp, fp=fp, fn=gt-tp,
                precision=tp/(tp+fp) if tp+fp else 0.0,
                recall=tp/gt if gt else 0.0,
                f1=2*tp/(gt+tp+fp) if gt+tp+fp else 0.0)


def read(prefix, include):
    data = collections.defaultdict(lambda: [0, 0, 0])
    frames = collections.defaultdict(int)
    with Path(str(prefix)+'.csv').open(newline='', encoding='utf-8') as stream:
        for row in csv.DictReader(stream):
            if int(row['class']) not in include:
                continue
            for split in (row['split'], 'all'):
                key = (int(row['size']), row['mode'], split, round(float(row['threshold']), 2))
                values = data[key]
                if int(row['class']) == min(include):
                    frames[key] += int(row['frames'])
                for i, column in enumerate(('gt', 'tp', 'fp')):
                    values[i] += int(row[column])
    return {key: dict(metrics(*value), frames=frames[key]) for key, value in data.items()}


def runtime_table(data):
    """User chose fewer lost boxes even at a substantial false-positive cost.
    Seek 99% retention of the reference's correct detections. If unreachable,
    stay within .2 percentage points of the measured best. Select the highest
    qualifying threshold, then enforce monotonicity conservatively downwards.
    """
    sizes = list(range(256, 641, 32))
    result = {}
    for size in sizes:
        best = data[size, 'crop_keep640', 'calibration', .01]['recall']
        target = min(.99, max(0, best-.002))
        result[size] = max(t/100 for t in range(1,51)
                           if data[size,'crop_keep640','calibration',t/100]['recall'] >= target)
    result[640] = .5
    for size in reversed(sizes[:-1]):
        result[size] = min(result[size], result[size+32])
    return result


def summarize(prefix, include, allow_partial=False):
    status = json.loads(Path(str(prefix)+'.status.json').read_text())
    if not status['complete'] and not allow_partial:
        raise ValueError('Evaluation is incomplete; cannot publish a calibration')
    data = read(prefix, include)
    fixed = runtime_table(data)
    rows = []
    target = data[640, 'full', 'calibration', .5]['recall']
    for size in range(256, 641, 32):
        candidates = [t/100 for t in range(1, 51)]
        equal = min(candidates, key=lambda t: (abs(data[size, 'full', 'calibration', t]['recall']-target), -t))
        if size == 640:
            equal = .5
        t = fixed[size]
        rows.append(dict(size=size, equal_recall_threshold=equal,
                         runtime_threshold=t,
                         full_at_050=data[size,'full','all',.5],
                         full_equal_recall=data[size,'full','all',equal],
                         crop_at_050=data[size,'crop','all',.5],
                         crop_reference=data[size,'crop_ref640','all',.5],
                         crop_runtime=data[size,'crop','all',t],
                         retained_at_050=data[size,'crop_keep640','all',.5],
                         retained_runtime=data[size,'crop_keep640','all',t],
                         retained_maximum=data[size,'crop_keep640','all',.01],
                         check_retained_runtime=data[size,'crop_keep640','check',t],
                         check_runtime=data[size,'crop','check',t],
                         check_at_050=data[size,'crop','check',.5],
                         check_reference=data[size,'crop_ref640','check',.5]))
    return dict(status=status, classes=sorted(include), rows=rows,
                selection='calibration split only; highest threshold retaining 99% of correct reference detections, or within .2pp of measured maximum if 99% unattainable; monotone 0.01..0.50; no precision-loss cap (user preference)',
                crop_rule='source >=640x640; centered native crop; full GT boxes inside crop with 16px border; partial/outside GT ignored; same eligible GT for 640 reference',
                split='FNV1a UTF-8 filename modulo 5 == 0 is check; remaining is calibration; not independent source sequences')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('prefix', type=Path)
    parser.add_argument('--models', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--allow-partial', action='store_true')
    args = parser.parse_args()
    result = summarize(args.prefix, set(range(9))-{3}, args.allow_partial)
    if args.models:
        result['onnx_sha256'] = {str(s): hashlib.sha256((args.models/f'{s}.onnx').read_bytes()).hexdigest() for s in range(256,641,32)}
    for row in result['rows']:
        def fmt(m): return f"P={m['precision']:.3%} R={m['recall']:.3%}"
        print(row['size'], 'full@.5', fmt(row['full_at_050']), 'equal', row['equal_recall_threshold'],
              fmt(row['full_equal_recall']), 'runtime', row['runtime_threshold'], fmt(row['crop_runtime']),
              f"kept={row['retained_runtime']['recall']:.3%}", 'ref', fmt(row['crop_reference']))
    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(json.dumps(result, ensure_ascii=False, indent=2)+'\n', encoding='utf-8')


if __name__ == '__main__':
    main()
