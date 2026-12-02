import subprocess,sys,os
n=int(sys.argv[1]) if len(sys.argv)>1 else 40
pat=sys.argv[2] if len(sys.argv)>2 else ''
img=os.path.expanduser('~/scribbler-work/vm/images/k1-work.img')+'?offset=%d'%(1488896*512)
d=subprocess.run(['debugfs','-c','-R','cat /printer_data/logs/klippy.log',img],capture_output=True).stdout.decode('latin1')
t=d[d.rfind('Starting Klippy'):]
import re
ls=[l for l in t.splitlines() if l.strip() and 'Stats' not in l and 'Resetting prediction' not in l and '_handle_query' not in l and 'nice =' not in l and 'registering remote' not in l and 'SHOW_WAVE' not in l and 'SHAKE DATA' not in l and not l.startswith(('Receive:','Sent ','Dumping','clocksync'))]
if pat: ls=[l for l in ls if re.search(pat,l)]
for l in ls[-n:]: print(re.sub(r'^\[(\w+)\] \S+ (\S+) \[root\] \[[^\]]*\] ',r'\1 \2 ',l)[:230])
