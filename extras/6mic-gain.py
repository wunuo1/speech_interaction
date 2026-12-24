#!/usr/bin/env python3
"""RDK X5 6mic: start | status | stop | once | watch. No ALSA open, no audio recording."""
import fcntl, os, signal, subprocess as sp, sys, time
from pathlib import Path
EMBEDDED = '__file__' not in globals()
ME = str(Path('/proc/self/exe' if EMBEDDED else __file__).resolve())
WATCH_CMD = [ME, 'watch'] if EMBEDDED else [sys.executable, ME, 'watch']
LOCK = Path('/run/rdkx5-6mic-gain.lock')
PCM = Path('/proc/asound/card0/pcm1c/sub0/status')
LOG = '/run/rdkx5-6mic-gain.log'

def running():
    return 'state: RUNNING' in ' '.join(PCM.read_text().split())

def board():
    for c in (0x40,0x42):
        if Path(f'/sys/bus/i2c/devices/5-{c:04x}/driver').resolve().name != 'es7210':
            raise RuntimeError('未确认两颗 ES7210，拒绝操作')
    if not PCM.exists(): raise RuntimeError('找不到 card0 PCM1 capture')

def get(c,r):
    return int(sp.check_output(['/usr/sbin/i2cget','-f','-y','5',hex(c),hex(r)],timeout=1),16)

def values():
    return [[get(c,r) for r in range(0x43,0x47)] for c in (0x40,0x42)]

def align():
    board()
    if not running():return False
    ref,cur=values()
    if ref != [0x1e]*4 or any(v not in (0x10,0x1e) for v in cur[:2]):
        raise RuntimeError('增益不是已验证的板端配置，跳过，避免覆盖手工调整')
    changed=False
    for r,old in zip((0x43,0x44),cur[:2]):
        if old==0x1e:continue
        if not running():return False
        sp.run(['/usr/sbin/i2cset','-f','-y','5','0x42',hex(r),'0x1e'],check=True,timeout=1)
        if get(0x42,r)!=0x1e:raise RuntimeError('回读失败 '+hex(r))
        changed=True
    if changed:print(time.strftime('%F %T'),'已对齐 ch4/ch5 = 0x1e',flush=True)
    return True

def owner():
    try:
        pid=int(LOCK.read_text());args=Path(f'/proc/{pid}/cmdline').read_bytes().split(b'\0')
        if EMBEDDED:
            if args[:3] == [os.fsencode(ME), b'watch', b''] and Path(f'/proc/{pid}/exe').resolve() == Path(ME):return pid
        elif args[1:3]==[os.fsencode(ME),b'watch']:return pid
    except (OSError,ValueError):pass
    return None

def watch():
    board()
    with LOCK.open('a+') as lock:
        fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB);lock.truncate(0);lock.write(str(os.getpid()));lock.flush()
        due=0;last=''
        while True:
            try:
                if not running():due=0
                elif time.monotonic()>=due:
                    align();due=time.monotonic()+1;last=''
            except (OSError,RuntimeError,sp.SubprocessError,ValueError) as e:
                if str(e)!=last:print(time.strftime('%F %T'),e,flush=True);last=str(e)
                due=time.monotonic()+2;time.sleep(.5)
            time.sleep(.08)

def main():
    if os.geteuid()!=0:sys.exit('请使用 sudo 或 root')
    action=sys.argv[1] if len(sys.argv)==2 else 'help';pid=owner()
    if action=='watch':watch()
    elif action=='start':
        if pid:print('已运行 PID',pid);return
        board()
        with open(LOG,'w') as out:
            child=sp.Popen(WATCH_CMD,stdin=sp.DEVNULL,stdout=out,stderr=out,start_new_session=True,cwd='/')
        for _ in range(25):
            if child.poll() is not None:sys.exit('启动失败，查看 '+LOG)
            if owner()==child.pid:print('已启动 PID',child.pid,'；采集开始后自动对齐 ch4/ch5，重启系统后失效');return
            time.sleep(.04)
        sys.exit('未确认启动，请检查 status')
    elif action=='stop':
        if pid:os.kill(pid,signal.SIGTERM)
        print('已停止自动校正，不主动修改当前增益')
    elif action=='status':
        print('后台:',('运行 PID '+str(pid)) if pid else '未运行','采集:', '运行中' if running() else '未运行');board()
        a,b=values();print('ch0-3:',*[hex(v) for v in a],' ch4-5:',*[hex(v) for v in b[:2]],' ch6-7:',*[hex(v) for v in b[2:]])
    elif action=='once':
        if not align():sys.exit('请在采集运行期间执行 once，或改用 start')
        print('已核对 ch4/ch5')
    else:print('用法: 6mic-gain start|status|stop|once|watch')
if __name__=='__main__':main()
