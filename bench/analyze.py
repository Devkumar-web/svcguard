#!/usr/bin/env python3
"""Reconstruct the guest dataset from the immutable serial transcript."""
import csv
import json
import math
from pathlib import Path
import random
import statistics as stats
import sys

NS=10**9
MS=10**6
PROFILES=("steady","burst","crash","blocked","forced")
POLICIES=("fixed","adaptive")


def check(condition,message):
    if not condition:
        raise ValueError(message)


def record(columns,line):
    fields=line.split(",")
    check(len(fields)==len(columns),"Truncated record "+line)
    return {k: v if k=="profile" else int(v) for k,v in zip(columns,fields)}


def table(path,rows):
    with path.open("w",newline="") as f:
        writer=csv.DictWriter(f,fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def jsonl(path,rows):
    with path.open("w") as f:
        for row in rows:
            print(json.dumps(row,separators=(",",":")),file=f)


def quantile(values,fraction):
    return sorted(values)[math.ceil(len(values)*fraction)-1] if values else None


def distribution(values):
    return dict(n=len(values),median=stats.median(values) if values else None,p95=quantile(values,.95))


def resource(out,mode,lines):
    seconds=3600 if mode=="soak" else 60
    workers=0 if mode=="idle" else 8
    columns="time_ns rss_kib cpu_ticks hz fds children overwritten newest".split()
    rows=[record(columns,line[12:]) for line in lines if line.startswith("SG_RESOURCE ")]
    config=[line[10:] for line in lines if line.startswith("SG_CONFIG ")]
    check(len(rows)==seconds//5+1 and len(config)>0,"Missing resources or manifest")
    (out/"workload.conf").write_text("\n".join(config)+"\n")
    table(out/"resources.csv",rows)
    a=rows[0]
    for i,r in enumerate(rows):
        check(r["hz"]==a["hz"]>0 and abs(r["time_ns"]-a["time_ns"]-i*5*NS)<NS,
              "Missing or mistimed resource sample")
        check(r["cpu_ticks"]>=rows[i-1 if i else 0]["cpu_ticks"],"CPU counter went backwards")
    def cpu(b):
        return 100*(b["cpu_ticks"]-a["cpu_ticks"])/a["hz"]/((b["time_ns"]-a["time_ns"])/NS)
    rss=[r["rss_kib"] for r in rows]
    elapsed=[int(l.split()[1]) for l in lines if l.startswith("SG_ELAPSED ")]
    check(len(elapsed)==1 and elapsed[0]>=seconds*NS,"Incomplete duration")
    result=dict(workers=workers,elapsed_s=elapsed[0]/NS,cpu_pct=cpu(rows[-1]),
                first_60s_cpu_pct=cpu(rows[12]),peak_rss_kib=max(rss),rss_delta_kib=rss[-1]-rss[0],
                samples=len(rows),fd_range=[min(r["fds"] for r in rows),max(r["fds"] for r in rows)],
                event_loss=max(r["overwritten"] for r in rows),new_events=rows[-1]["newest"]-a["newest"],
                children=sorted(set(r["children"] for r in rows)),failures=0)
    result["passed"]=(result["children"]==[workers] and result["event_loss"]==result["new_events"]==0
                      and result["fd_range"]==[a["fds"]]*2 and max(rss)<=8192 and cpu(rows[12])<=2)
    return result


def parse_batches(out,lines):
    columns=("index seed profile start_ns first_ns onset_ns restore_ns recovered_ns end_ns "
             "delay_ns interval_ms pid replacement generation batch_lag_ns offset_ns").split()
    batches=[]
    batch=None
    for line in lines:
        if line.startswith("SG_BATCH "):
            check(batch is None,"Unfinished batch")
            _,base,timeout,policy=line.split()
            batch=dict(base=int(base),timeout_ms=int(timeout),policy=policy,
                       config=[],trials=[],events=[],probes=[])
        elif line=="SG_BATCH_END":
            check(batch is not None,"Unexpected end")
            batches.append(batch)
            batch=None
        elif line.startswith(("SG_CONFIG ","SG_TRIAL ","SG_EVENT ","SG_PROBE ")):
            check(batch is not None,"Data outside batch")
            tag,data=line.split(" ",1)
            if tag=="SG_CONFIG":
                batch["config"].append(data)
            elif tag=="SG_TRIAL":
                batch["trials"].append(record(columns,data))
            elif tag=="SG_PROBE":
                batch["probes"].append(record(["time_ns","latency_ns","ok","baseline"],data))
            else:
                event=dict(item.split("=",1) for item in data.split())
                check(int(event["sequence"])==len(batch["events"])+1 and
                      int(event["overwritten"])==0,"Event loss")
                batch["events"].append(event)
    check(batch is None,"Truncated batch")
    return batches


def evaluate(out,mode,lines):
    pilot=mode=="pilot"
    seeds=[101,102] if pilot else list(range(1,31))
    thresholds=[1000] if pilot else [1000,500,2000]
    batches=parse_batches(out,lines)
    check(len(batches)==(2 if pilot else 30),"Wrong number of paired batches")
    rows,events,ground,probes=[],[],[],[]
    seen=set()
    (out/"manifests").mkdir(exist_ok=True)
    for i,b in enumerate(batches):
        key=dict(batch=i,base=b["base"],timeout_ms=b["timeout_ms"],policy=b["policy"])
        cfg="\n".join(b["config"])+"\n"
        check(len(b["trials"])==(10 if pilot else 30) and cfg.count("[service ")==1+len(b["trials"]),
              "Incomplete trial batch")
        check(cfg.count("health="+b["policy"]+"\n")==len(b["trials"]) and
              cfg.count(f'timeout_ms={b["timeout_ms"]}\n')==len(b["trials"]),"Wrong manifest")
        (out/"manifests"/f"{i:02d}.conf").write_text(cfg)
        check(len({e["instance"] for e in b["events"]})==1,"Instance changed")
        instance=b["events"][0]["instance"]
        check(instance not in seen,"Reused instance")
        seen.add(instance)
        events.extend(key|e for e in b["events"])
        check({p["baseline"] for p in b["probes"]}=={0,1},"Missing sibling probes")
        probes.extend(key|p for p in b["probes"])
        ground.extend(key|dict(kind="ping")|p for p in b["probes"])
        for j,r in enumerate(b["trials"]):
            profile=r["profile"]
            check(r["index"]==j and r["seed"]==key["base"]+j//5 and profile==PROFILES[j%5],
                  "Trial identity mismatch")
            check(r["start_ns"]<r["first_ns"]<r["onset_ns"]<r["end_ns"],"Invalid timestamps")
            lifecycle=[e for e in b["events"] if e["service"]==f"s{j}"]
            def times(event,cause):
                return [int(e["time_ns"]) for e in lifecycle if e["event"]==event and e["cause"]==cause]
            watchdog=times("term","watchdog_timeout")
            detections=times("finished","signal_exit") if profile=="crash" else watchdog
            detection=detections[0] if detections else 0
            fault=profile in PROFILES[2:]
            recovered=r["recovered_ns"]
            check(any(e["event"]=="running" and int(e["pid"])==r["pid"] for e in lifecycle),
                  "Missing original worker")
            if recovered:
                check(r["onset_ns"]<=recovered<=r["onset_ns"]+30*NS and r["pid"]!=r["replacement"] and
                      any(e["event"]=="running" and int(e["pid"])==r["replacement"] and
                          int(e["generation"])>=2 for e in lifecycle),"Unverified replacement")
            if fault and not recovered:
                check(r["end_ns"]-r["onset_ns"]>=30*NS,"Short observation horizon")
            if detection:
                check(detection>=r["onset_ns"] and (not recovered or detection<=recovered),"Invalid detection order")
            escalated=bool(times("kill","watchdog_timeout"))
            ground.append(key|dict(kind="sensor")|r)
            rows.append(key|r|dict(cold_ms=(r["first_ns"]-r["start_ns"])/MS,
                detection_ms=(detection-r["onset_ns"])/MS if detection else None,
                recovery_ms=(recovered-r["onset_ns"])/MS if recovered else None,
                escalated=escalated,false_restarts=0 if fault else len(watchdog),
                healthy_hours=0 if fault else (r["end_ns"]-r["first_ns"])/(3600*NS)))
    table(out/"trials.csv",rows)
    table(out/"probes.csv",probes)
    jsonl(out/"events.jsonl",events)
    jsonl(out/"ground-truth.jsonl",ground)
    result=dict(trials=len(rows),batches=len(batches),horizon_s=30,excluded=0,
                cold_start_ms=distribution([r["cold_ms"] for r in rows]),groups=[],paired=[],
                bootstrap_seed=410,bootstrap_resamples=2000)
    differences=[]
    rng=random.Random(410)
    for t in thresholds:
        for policy in POLICIES:
            subset=[r for r in rows if r["timeout_ms"]==t and r["policy"]==policy]
            for profile in PROFILES:
                group=[r for r in subset if r["profile"]==profile]
                check(sorted(r["seed"] for r in group)==seeds,"Missing or duplicated seed")
                hours=sum(r["healthy_hours"] for r in group)
                false=sum(r["false_restarts"] for r in group)
                recovery=[r["recovery_ms"] for r in group if r["recovery_ms"] is not None]
                result["groups"].append(dict(timeout_ms=t,policy=policy,profile=profile,n=len(group),
                    detection_ms=distribution([r["detection_ms"] for r in group if r["detection_ms"] is not None]),
                    recovery_ms=distribution(recovery),unrecovered=len(group)-len(recovery) if not hours else None,
                    escalations=sum(r["escalated"] for r in group),healthy_hours=hours,false_restarts=false,
                    false_per_hour=false/hours if hours else None))
        for profile in PROFILES[2:]:
            pairs={}
            for r in rows:
                if r["timeout_ms"]==t and r["profile"]==profile:
                    pairs.setdefault(r["seed"],{})[r["policy"]]=r
            deltas=[]
            for seed,pair in sorted(pairs.items()):
                x,y=pair["fixed"],pair["adaptive"]
                check((x["offset_ns"],x["delay_ns"])==(y["offset_ns"],y["delay_ns"]),"Unpaired schedule")
                delta=None
                if x["recovery_ms"] is not None and y["recovery_ms"] is not None:
                    delta=y["recovery_ms"]-x["recovery_ms"]
                    deltas.append(delta)
                differences.append(dict(timeout_ms=t,profile=profile,seed=seed,adaptive_minus_fixed_ms=delta))
            boot=[stats.median(rng.choices(deltas,k=len(deltas))) for _ in range(2000)] if deltas else []
            result["paired"].append(dict(timeout_ms=t,profile=profile,n=len(deltas),
                median_delta_ms=stats.median(deltas) if deltas else None,
                ci95_ms=[quantile(boot,.025),quantile(boot,.975)]))
    table(out/"pairs.csv",differences)
    for label,flag in (("baseline",1),("injection_window",0)):
        sample=[p for p in probes if p["baseline"]==flag]
        result[label]=dict(requests=len(sample),failed=sum(1-p["ok"] for p in sample),
                           latency_ms=distribution([p["latency_ns"]/MS for p in sample if p["ok"]]))
    primary=next(g for g in result["groups"] if g["policy"]=="fixed" and
                 g["timeout_ms"]==1000 and g["profile"]=="blocked")
    result["passed"]=(not primary["unrecovered"] and primary["recovery_ms"]["p95"]<=2000 and
                      all(not g["unrecovered"] for g in result["groups"]) and
                      not result["baseline"]["failed"] and not result["injection_window"]["failed"])
    return result


def main(out):
    mode=json.loads((out/"environment.json").read_text())["mode"]
    lines=(out/f"1-stable-{mode}.log").read_text(errors="replace").splitlines()
    check("SG_PASS "+mode in lines and "SG_FAIL" not in lines,"Guest did not pass")
    result=evaluate(out,mode,lines) if mode in ("pilot","study") else resource(out,mode,lines)
    (out/"summary.json").write_text(json.dumps(result,indent=2,allow_nan=False)+"\n")
    print(mode,"passed" if result["passed"] else "outside release targets",flush=True)


if __name__=="__main__":
    main(Path(sys.argv[1]))
