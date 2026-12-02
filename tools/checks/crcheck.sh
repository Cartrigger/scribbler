#!/bin/bash
HERE=$(cd "$(dirname "$0")" && pwd)
# crcheck.sh [max seconds]: press "Start detecting" on the CR-10 SE, watch until an error or the time is up; report
cd /tmp/scribbler-cr
for p in $(ps -C qemu-system-arm -o pid=); do echo "$(tr '\0' ' ' < /proc/$p/cmdline | grep -o 'chip=[0-9]'): $(ps -o pcpu= -p $p)% average"; done
$HERE/tc.sh 206 442 c0 6
st(){ printf '{"execute":"qmp_capabilities"}\n{"execute":"qom-get","arguments":{"path":"/machine","property":"state"}}\n' | socat -t2 - unix-connect:/tmp/scribbler-cr/mcu-qmp.sock | tail -1 | cut -c13-120; }
T=$SECONDS; until [ $((SECONDS-T)) -ge ${1:-480} ]; do sleep 30; r=$(python3 $HERE/klogc.py 40000 'shutdown: |Internal error|"code": ?"key|Unable to' | grep -v "Command request" | tail -1); [ -n "$r" ] && break; st; done
echo "after $((SECONDS-T)) s: $r" | cut -c1-200
$HERE/tc.sh 136 5 c1 2
for n in mcu nozzle; do python3 ~/my-projects/scribbler/tools/klipper-proto.py decode $n-dict.json < tap-$n.log > $n.dec 2>/dev/null; done
python3 - <<'PY'
# every homing across both chips: how long it ran, how it ended, and how well each chip's 10 ms reports kept to the host's time
D={n:[l.split() for l in open('/tmp/scribbler-cr/%s.dec'%n) if len(l.split())>2] for n in ('mcu','nozzle')}
kv=lambda l,k: int([x for x in l if x.startswith(k+'=')][0].split('=')[1])
for n in D:
    starts=[float(l[0]) for l in D[n] if l[2]=='trsync_start']
    for i,t0 in enumerate(starts):
        t1=starts[i+1] if i+1<len(starts) else 1e9
        W=[l for l in D[n] if t0<=float(l[0])<t1]
        reps=[(float(l[0]),kv(l,'clock')) for l in W if l[2]=='trsync_state' and l[1]=='mcu>' and 'can_trigger=1' in l]
        end=[kv(l,'trigger_reason') for l in W if l[2]=='trsync_state' and l[1]=='mcu>' and 'can_trigger=0' in l][:1]
        if len(reps)<5: continue
        gaps=[(b[0]-a[0])*1e3 for a,b in zip(reps,reps[1:])]
        rate=((reps[-1][1]-reps[0][1])%(1<<32))/120e6/(reps[-1][0]-reps[0][0])
        print('%-6s homing at %7.1f s: %4d reports, ended reason %s; chip clock/host time %.4f; report spacing mean %.2f max %.2f ms'%(n,t0,len(reps),end,rate,sum(gaps)/len(gaps),max(gaps)))
PY
