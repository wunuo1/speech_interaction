"""板端合成回放。只用虚拟 PCM、隔离配置与本机模拟 LLM，不调用真实问答。"""
import http.server, json, os, shutil, signal, socket, subprocess as sp, tempfile, threading, time, wave
from pathlib import Path
from urllib.request import urlopen
import numpy as np
import sys

# python3 tests/name.py --ring：不先唤醒，在不同方向直接提问。
# --ring-switch：一轮提问后开关门控并持续喂帧，捕获六麦 CAE 输出通道断言。
SWITCH = '--ring-switch' in sys.argv
RING = SWITCH or '--ring' in sys.argv

# --line：四麦免唤醒，侧向、正面和换向；应当完全不触发唤醒词。
LINE = '--line' in sys.argv
assert not (RING and LINE)

ROOT = Path(__file__).resolve().parents[1]
class Reply(http.server.BaseHTTPRequestHandler):
    calls = 0
    def do_POST(self):
        self.rfile.read(int(self.headers['Content-Length']))
        Reply.calls += 1
        if not (RING or LINE) and Reply.calls==1:
            time.sleep(10) # 第一轮无声思考期间，第二次连说打断
        try:
            self.send_response(200); self.send_header('Content-Type','text/event-stream'); self.end_headers()
            self.wfile.write('data: {"choices":[{"delta":{"content":"模拟回答成功。"}}]}\n\ndata: [DONE]\n\n'.encode())
        except (BrokenPipeError, ConnectionResetError):
            pass  # 打断时客户端主动关闭旧的 SSE 连接

def test(tmp, llm):
    for folder in ['scripts','web','res','lib','bin']:
        shutil.copytree(ROOT/folder,tmp/folder,symlinks=True)
    (tmp/'build').mkdir()
    for f in (ROOT/'build').glob('libspeech_agent_all.so*'):
        shutil.copy2(f,tmp/'build'/f.name,follow_symlinks=False)
    shutil.copy2(ROOT/'build/speech_chat_demo',tmp/'build')
    for name in ['asr_res','tts_res']:
        (tmp/name).symlink_to((ROOT/name).resolve())
    (tmp/'config').mkdir()
    (tmp/'config/llm.json').write_text(json.dumps(dict(api_key='local-test-only',base_url=f'http://127.0.0.1:{llm.server_port}/v1')))
    env=os.environ.copy(); env.pop('DEEPSEEK_API_KEY',None)
    env['NO_PROXY']=env['no_proxy']='127.0.0.1'
    fifo=tmp/'audio'; os.mkfifo(fifo)
    conf=tmp/'alsa.conf'; conf.write_text('''</usr/share/alsa/alsa.conf>
pcm.sim { type file slave.pcm "null" file "/dev/null" infile "%s" format "raw" }\n''' % fifo)
    env['ALSA_CONFIG_PATH']=str(conf)
    log=open(tmp/'test.log','w')
    def synth(text):
        f=tmp/'sample.wav'
        sp.run(['bash','scripts/run.sh','--say',text,'--say-out',str(f),'--tts-voice','x3_yifei'],cwd=tmp,env=env,check=True,timeout=35,stdout=log,stderr=log)
        with wave.open(str(f)) as w:
            assert (w.getnchannels(),w.getframerate(),w.getsampwidth())==(1,16000,2)
            return np.frombuffer(w.readframes(w.getnframes()),'<i2')
    if RING or LINE:
        phrase = '给我推荐一本科幻小说'
        question = synth(phrase).astype(float)
        t = np.arange(len(question))
        chunks = [np.zeros((3*16000,8),dtype='<i2')]
        rng = np.random.default_rng(20261222)
        angles = (0,) if SWITCH else (0,120,240,60,180,300)
        if LINE:
            angles = (60,-60,0,30,-30,80,-80,0)
        for angle in angles:
            if LINE:
                # 线阵间距 35 mm。留出上一轮模拟回复结束时间，避免测试打断路径。
                chunk = np.zeros((len(t)+8*16000,8),dtype='<i2')
                for ch in range(4):
                    delay = 16000*.035/343*(ch-1.5)*np.sin(np.deg2rad(angle))
                    chunk[:len(t),ch] = np.interp(t+delay,t,question)*.18
                chunk[:,:4] += rng.normal(0,35,(len(chunk),4)).astype('<i2')
                chunks.append(chunk)
                continue
            # 35 mm 半径，六路按声程差延时，两个回采通道保持静音。
            chunk = np.zeros((len(t)+5*16000,8),dtype='<i2')
            for ch in range(6):
                delay = 16000*.035/343*np.cos(np.deg2rad(angle-60*ch))
                chunk[:len(t),ch] = np.interp(t+delay,t,question)*.28
            chunk[:,:6] += rng.normal(0,10,(len(chunk),6)).astype('<i2')
            chunks.append(chunk)
        audio = np.concatenate(chunks).tobytes()
    else:
        wake=synth('土豆土豆'); linked=synth('土豆土豆你叫什么名字'); ask=synth('你叫什么名字')
        z=lambda sec:np.zeros(int(16000*sec))
        x=np.concatenate([z(3),wake,z(5),linked,z(8),linked,z(11),linked,z(11),wake,z(1.4),ask,z(12)])
        y=np.zeros((len(x),8),dtype='<i2')
        y[:,:4]=np.clip(x[:,None]*.6+np.random.default_rng(33).normal(0,10,(len(x),4)),-32768,32767)
        audio=y.tobytes()
    with socket.socket() as s:
        s.bind(('127.0.0.1',0)); port=s.getsockname()[1]
    url=f'http://127.0.0.1:{port}'
    def state(): return json.load(urlopen(url+'/api/state',timeout=2))
    fd=os.open(fifo,os.O_RDWR|os.O_NONBLOCK)
    p=sp.Popen(['stdbuf','-oL','-eL','bash','scripts/run.sh','--mic','sim','--mic-type','6mic' if RING else '4mic','--asr-source','engine','--vad-endpoint','--wake-word','tdtd','--asr-silence','250','--wake-gate','0','--no-tts','--web-addr','127.0.0.1','--web-port',str(port),'--duration','145'],cwd=tmp,env=env,stdout=log,stderr=log)
    try:
        ready=False; start=time.monotonic(); off=0
        while time.monotonic()-start<135 and off<len(audio) and p.poll() is None:
            if not ready:
                try: ready=state()['asr_ready']
                except OSError: pass
            try: n=os.write(fd,audio[off:off+16384] if ready else bytes(16384))
            except BlockingIOError: time.sleep(.01);continue
            if ready: off+=n
            time.sleep(n/256000)
        assert ready and off==len(audio)
        if SWITCH:
            # 先确保已选束，再模拟网页开关。旧版在 POST 成功后的下一帧才崩溃。
            from urllib.request import Request
            assert '6mic SET_BEAM(' in (tmp/'test.log').read_text(errors='replace')
            for enabled in (True, False):
                before = state()['stats']['asr_engine_bytes']
                req = Request(url+'/api/settings', json.dumps({'wake_gate': enabled}).encode(),
                              {'Content-Type': 'application/json'})
                with urlopen(req, timeout=3) as response:
                    assert response.status == 200
                deadline = time.monotonic()+4
                sent = 0
                while sent < 256000 and time.monotonic() < deadline and p.poll() is None:
                    try:
                        n = os.write(fd, bytes(8192))
                    except BlockingIOError:
                        time.sleep(.01)
                        continue
                    sent += n
                    time.sleep(n/256000)
                assert sent >= 256000 and p.poll() is None
                after = state()
                assert after['settings']['wake_gate'] == enabled
                assert after['stats']['asr_engine_bytes'] > before
            assert '6mic SET_BEAM(-1)' not in (tmp/'test.log').read_text(errors='replace')
        assert urlopen(url+'/healthz',timeout=2).read().strip()==b'ok'
        with urlopen(url+'/api/events',timeout=3) as r:
            hello=next(json.loads(line[6:]) for line in r if line.startswith(b'data: '))
            assert hello['kind']=='hello' and hello['endpoint_mode']=='vad'
        d=state(); users=[e['text'] for e in d['conversation'] if e['role']=='user']
        hits=(tmp/'test.log').read_text(errors='replace').count('WAKE  土豆土豆')
        print([l for l in (tmp/'test.log').read_text(errors='replace').splitlines() if 'wake cut:' in l or 'BARGE ' in l or 'DROP  ' in l]);print('WAKE',hits,'USER',users,'MOCK',Reply.calls,'replies',d['stats']['replies'])
        if LINE:
            text = (tmp/'test.log').read_text(errors='replace')
            assert all('4mic SET_BEAM(%d)' % b in text for b in (0,1,2))
            assert d['stats']['asr_source'] == 'engine' and not d['stats']['errors']
        if RING or LINE:
            assert hits == 0 and users == [phrase]*len(angles)
            assert Reply.calls == d['stats']['replies'] == len(angles)
        else:
            assert hits==5 and users==['你叫什么名字']*4 and Reply.calls==4 and d['stats']['replies']==3
    finally:
        p.send_signal(signal.SIGINT); os.close(fd)
        try:p.wait(9)
        except sp.TimeoutExpired:p.kill();p.wait()
        log.close()
        if p.returncode or not ready: print('process',p.returncode)
    assert p.returncode==0
if __name__=='__main__':
    with tempfile.TemporaryDirectory(prefix='si-test-') as work, http.server.ThreadingHTTPServer(('127.0.0.1',0),Reply) as server:
        threading.Thread(target=server.serve_forever,daemon=True).start()
        try: test(Path(work),server)
        except Exception:
            log=Path(work)/'test.log'
            if log.exists():
                print('\n'.join(s for s in log.read_text(errors='replace').splitlines() if any(x in s for x in ['RESET ','SET_BEAM','WAKE  ','USER  ','[ASR]','ERROR ','失败','[exit]','vad begin','vad speech finish']))[-2600:])
            raise
        finally: server.shutdown()
