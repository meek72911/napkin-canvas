#!/usr/bin/env python3
"""Independent acceptance runner. No network except the fixture's loopback server.
Run on Linux or Windows: python tools/windows_acceptance.py --binary PATH --out NEW_DIR
Windows-only native test: add --gui. Use --require-d3d to require D3D (may use software WARP).
Add --baseline PATH to compare two executables in the same Windows session.
Fresh-process latency (not OS-cold) and warm server latency are measured separately.
Never run GUI capture on a personal desktop; only an isolated, disposable QA session.
"""
import argparse, base64, hashlib, json, math, os, pathlib, platform, queue, re
import socket, statistics, struct, subprocess, sys, threading, time, urllib.request, zlib

PNG = b'\x89PNG\r\n\x1a\n'
W, H = 640, 360

def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind+data)&0xffffffff)

def png_rgb(w, h, rows):
    return PNG + chunk(b"IHDR", struct.pack(">IIBBBBB",w,h,8,2,0,0,0)) + chunk(b"IDAT",zlib.compress(b"".join(b"\0"+r for r in rows))) + chunk(b"IEND",b"")

def png_meta(data, expected=None):
    assert data[:8] == PNG, "not a PNG"
    i, size, seen, payload = 8, None, [], []
    while i < len(data):
        n = struct.unpack(">I",data[i:i+4])[0]
        tag, body = data[i+4:i+8],data[i+8:i+8+n]
        assert i+12+n <= len(data), "truncated PNG"
        assert zlib.crc32(tag+body)&0xffffffff == struct.unpack(">I",data[i+8+n:i+12+n])[0], "PNG CRC mismatch"
        if tag == b"IHDR": size=struct.unpack(">II",body[:8])
        if tag == b"IDAT": payload.append(body)
        seen.append(tag)
        i += 12+n
    assert i == len(data) and seen[0]==b"IHDR" and seen[-1]==b"IEND" and payload and size, "incomplete PNG"
    assert len(zlib.decompress(b"".join(payload)))>0, "empty PNG"
    if expected: assert size == expected, (size,expected)
    return dict(width=size[0],height=size[1],bytes=len(data),sha256=sha(data))

def sha(data): return hashlib.sha256(data).hexdigest()

def summary(xs):
    if not xs: return None
    vals=sorted(xs)
    return dict(n=len(vals),p50_ms=round(statistics.median(vals),3),p95_ms=round(vals[math.ceil(.95*len(vals))-1],3),p99_ms=round(vals[math.ceil(.99*len(vals))-1],3),min_ms=round(vals[0],3),max_ms=round(vals[-1],3),samples_ms=[round(x,3) for x in xs])

def mem_sample(pid):
    if sys.platform.startswith("linux"):
        try:
            data=pathlib.Path(f"/proc/{pid}/status").read_text()
            vals={k:int(v) * 1024 for k,v in re.findall(r"^(VmRSS|VmHWM):\s+(\d+) kB",data,re.M)}
            return {"rss_bytes":vals.get("VmRSS"),"os_peak_rss_bytes":vals.get("VmHWM")}
        except (OSError,ValueError): return {}
    if sys.platform == "win32":
        import ctypes as C
        from ctypes import wintypes as T
        k=C.WinDLL("kernel32",use_last_error=True); p=C.WinDLL("psapi",use_last_error=True)
        k.OpenProcess.argtypes=[T.DWORD,T.BOOL,T.DWORD]; k.OpenProcess.restype=T.HANDLE
        k.CloseHandle.argtypes=[T.HANDLE]
        class PMC(C.Structure):
            _fields_=[("cb",T.DWORD),("PageFaultCount",T.DWORD)]+[(x,C.c_size_t) for x in ("PeakWorkingSetSize","WorkingSetSize","QuotaPeakPagedPoolUsage","QuotaPagedPoolUsage","QuotaPeakNonPagedPoolUsage","QuotaNonPagedPoolUsage","PagefileUsage","PeakPagefileUsage")]
        p.GetProcessMemoryInfo.argtypes=[T.HANDLE,C.POINTER(PMC),T.DWORD]
        h=k.OpenProcess(0x410,False,pid)
        if not h: return {}
        try:
            m=PMC(); m.cb=C.sizeof(m)
            if p.GetProcessMemoryInfo(h,C.byref(m),m.cb):
                return {"rss_bytes":m.WorkingSetSize,"os_peak_rss_bytes":m.PeakWorkingSetSize}
            return {}
        finally: k.CloseHandle(h)
    return {}

def Linux_pss(pid):
    if not sys.platform.startswith("linux"): return None
    try:
        txt=pathlib.Path(f"/proc/{pid}/smaps_rollup").read_text()
        m=re.search(r"^Pss:\s+(\d+) kB",txt,re.M)
        return int(m[1])*1024 if m else None
    except OSError:return None

def freeport():
    with socket.socket() as s: s.bind(("127.0.0.1",0));return s.getsockname()[1]

def fixture(board,count=3):
    board.mkdir(parents=True)
    assets=board/"assets";assets.mkdir()
    image=assets/"mark #%.png"
    image.write_bytes(png_rgb(8,8,[b"\xf5\x58\x31"*8 if i<4 else b"\x19\xb3\x8e"*8 for i in range(8)]))
    (assets/"style.css").write_text('html,body{margin:0;background:#f5f2e8;color:#192837}main{padding:32px}h1{font:700 34px sans-serif;margin:0 0 16px}.mark{width:80px;height:80px;background:#4965b5}img{width:80px;height:80px}p{font:18px sans-serif}',encoding="utf8")
    for i in range(count):
        title="Napkin native QA"
        # Percent and fragment encodings are important on both OSes; an absolute
        # file URI checks the Windows drive boundary without actual remote UNC I/O.
        uri=(image.as_uri() if i==1 else "assets/mark%20%23%25.png")
        (board/f"{i+1:02d}-card.html").write_text('<!doctype html><html><head><meta charset="utf-8"><meta name="canvas-viewport" content="640x360"><title>QA '+str(i+1)+'</title><link rel="stylesheet" href="assets/style.css"></head><body><main><h1 id="title">'+title+'</h1><p>QA fixture: no remote assets.</p><div class="mark"></div><img src="'+uri+'" alt="QA mark"></main></body></html>\n',encoding="utf8",newline="\n")
    return board/"01-card.html"


def wheel_trace():
    return [dict(op="wheel", x=450, y=320, dx=16 if i%3==0 else 0,
                 dy=40 if i//10%2 else -40, zoom=(i%3!=0)) for i in range(120)]

def digest(obj):
    return sha(json.dumps(obj,sort_keys=True,separators=(",",":")).encode())

def settle(ask):
    deadline=time.monotonic()+30
    while time.monotonic()<deadline:
        state=ask(op="state")
        if not state["frame"]["pending"] and not state["frame"]["fastCamera"]:
            return state
        time.sleep(.1)
    raise TimeoutError("camera or texture queue never settled")

def renderer(mode,frames,log,require_d3d,baseline):
    paths={frame["byCpu"] for frame in frames}
    assert len(paths)==1,"renderer changed during measurement"
    cpu=paths.pop()
    if mode in ("cpu","refuse"):
        assert cpu,"forced/failure CPU path was not used"
    if mode=="refuse":
        assert "frames in a row: 3" in log,"no proof of the three injected render failures"
    if require_d3d and (mode=="d3d" or (mode=="default" and baseline)):
        assert not cpu,"D3D unavailable (CPU fallback)"
    adapter=None
    if mode!="cpu" and not baseline:
        entries=[json.loads(line.removeprefix("NAPKIN_D3D ")) for line in log.splitlines() if line.startswith("NAPKIN_D3D ")]
        if not entries and cpu and not require_d3d:
            return cpu,None
        assert entries,"missing adapter evidence"
        adapter=entries[-1]
        assert all(item==adapter for item in entries),"adapter changed"
        assert adapter["kind"] in ("warp","software","non_software","unknown"),adapter
        assert adapter["driver"] in ("hardware","warp"),adapter
        assert {"description","vendor_id","device_id","flags","feature_level"}<=adapter.keys(),adapter
        prefer_cpu=mode=="default" and adapter["kind"] in ("warp","software")
        assert adapter["policy"]==("cpu" if prefer_cpu else "d3d"),adapter
        if prefer_cpu or require_d3d:
            assert cpu==(prefer_cpu or mode=="refuse"),"renderer inconsistent with policy"
    return cpu,adapter

def compare(before,after):
    for field in ("fixture_sha256","trace_sha256","camera_sha256","viewport","dpi","board_cards","mode"):
        assert before[field]==after[field],f"not comparable: {field}"
    def delta(a,b):
        return dict(baseline=a,candidate=b,change_percent=round(100*(b-a)/a,2) if a else None)
    result={"baseline_cpu":before["by_cpu"],"candidate_cpu":after["by_cpu"],
            "observed_os_peak_bytes":delta(before["observed_os_peak_bytes"],after["observed_os_peak_bytes"])}
    for metric in ("qa_roundtrip","draw_instrumentation","acquire"):
        a,b=before[metric],after[metric]
        assert a["n"]==b["n"]
        result[metric]={k:delta(a[k],b[k]) for k in ("p50_ms","p95_ms","p99_ms")}
    return result

def editor_workflow(ask,post_keys,board,out,capture):
    def key(name,**mods):
        return ask(op="shortcut",key=name,**mods)
    def edit(name):
        return ask(op="editor_key",key=name,primary=True)
    def x_of(state,card):
        return next(c["screen"]["x"] for c in state["cards"] if c["id"]==card)
    state=key("Escape")
    first,second=state["cards"][:2]
    card=first["id"]
    assert not state["selected_cards"]
    post_keys()
    deadline=time.monotonic()+5
    while time.monotonic()<deadline:
        state=ask(op="state")
        if state["selected_cards"]:break
        time.sleep(.05)
    assert state["selected_cards"]==[card],"posted Win32 Tab did not select first artboard"
    assert key("Tab")["selected_cards"]==[second["id"]],"forward selection"
    state=key("Tab",shift=True)
    assert state["selected_cards"]==[card],"backward selection"
    x=x_of(state,card)
    moved=x_of(key("ArrowRight",shift=True),card)
    assert moved>x,"card nudge"
    assert x_of(key("z",primary=True),card)==x,"board undo"
    assert x_of(key("y",primary=True),card)==moved,"board redo"
    assert x_of(key("z",primary=True),card)==x,"restore card"
    assert key("Enter")["active_artboard_id"]==card,"enter artboard"
    key("2",shift=True)
    settle(ask)
    box=ask(op="element_rect",card_id=card,selector="#title")["screen"]
    state=ask(op="click",x=box["x"]+min(20,box["w"]/2),y=box["y"]+box["h"]/2)
    assert state.get("selected_element"),"heading hit-test failed"
    inline=key("Enter").get("inline_editor")
    assert inline and inline["text"]=="Napkin native QA","start inline edit"
    edit("KeyA")
    ask(op="ime_commit",text="Native QA draft")
    assert edit("ArrowLeft")["inline_editor"]["caret"]==10,"Ctrl+Left"
    assert edit("ArrowRight")["inline_editor"]["caret"]==15,"Ctrl+Right"
    assert edit("Backspace")["inline_editor"]["text"]=="Native QA ","Ctrl+Backspace"
    new="Native QA Δ"
    assert ask(op="ime_commit",text="Δ")["inline_editor"]["text"]==new
    path=board/pathlib.Path(first["html_path"]).name
    old=path.read_bytes()
    expected=old.replace(b"Napkin native QA",new.encode(),1)
    assert expected!=old
    assert not edit("Enter").get("inline_editor")
    assert path.read_bytes()==expected,"inline commit changed unrelated bytes or failed"
    key("z",primary=True)
    assert path.read_bytes()==old,"source undo"
    key("y",primary=True)
    assert path.read_bytes()==expected,"source redo"
    settle(ask)
    screenshot=capture(out/"gui-edited.png")
    key("e",primary=True)
    ask(op="click_hud",id="pdf-menu:scope-selected")
    state=ask(op="click_hud",id="pdf-menu:original")
    pdf=board/"slide-export.pdf"
    assert pdf.exists(),state.get("toast")
    data=pdf.read_bytes()
    assert data.startswith(b"%PDF-") and len(re.findall(rb"/Type\s*/Page\b",data))==1,"selected PDF"
    (out/"gui-selected.pdf").write_bytes(data)
    for _ in range(3):key("Escape")
    state=key("s")
    x,y=(d/2 for d in state["viewport"])
    shapes=lambda st:[c["id"] for c in st["cards"] if c["kind"]=="shape"]
    drawn=ask(op="drag",x1=x-60,y1=y-40,x2=x+60,y2=y+40,steps=8)
    assert len(shapes(drawn))==1,"shape drag"
    assert not shapes(key("z",primary=True)),"shape undo"
    assert shapes(key("y",primary=True))==shapes(drawn),"shape redo"
    return dict(input="posted Win32 Space and Tab keydown/up, then QA socket commands",
                selection_cycle=True,shape_create_undo_redo=True,
                board_nudge_undo_redo=True,heading_hit=True,word_navigation_delete=True,
                unicode_commit=True,source_undo_redo=True,original_sha256=sha(old),
                edited_sha256=sha(expected),screenshot=screenshot,selected_pdf_pages=1,pdf_sha256=sha(data))

class Runner:
    def __init__(self,args):
        self.binary=str(pathlib.Path(args.binary).resolve())
        self.out=pathlib.Path(args.out).resolve();self.out.mkdir(parents=True,exist_ok=False)
        self.board=self.out/"QA board Δ # %";self.page=fixture(self.board)
        home=self.out/"home";home.mkdir()
        self.env=dict(os.environ,HOME=str(home),USERPROFILE=str(home),NAPKIN_HOME=str(home/".napkin"),NAPKIN_DATA_DIR=str(home/"data"))
        # Avoid inherited public service settings/credentials and avoid capturing anything except generated test data.
        for k in list(self.env):
            if k.startswith("NAPKIN_") and k not in ("NAPKIN_HOME","NAPKIN_DATA_DIR"):self.env.pop(k)
        self.report=dict(platform=platform.platform(),machine=platform.machine(),python=platform.python_version(),binary_sha256=sha(pathlib.Path(self.binary).read_bytes()),binary_bytes=pathlib.Path(self.binary).stat().st_size,tests={},measurements={},limitations=["Fresh process does not mean cold OS cache","RSS = Linux resident set / Windows working set; report metrics separately","PSS only available on Linux and not compared to Windows","GUI QA commands are synthetic input; not physical mouse or DPI hardware proof"])
        self.report["method"]="Median p50 and nearest-rank p95/p99. Small samples have coarse tails. GUI starts fit after ten warm-up commands. One serial trace per process. Negative change means lower time or memory."
        self.report["harness_sha256"]=sha(pathlib.Path(__file__).read_bytes())
        self.i=0
    def test(self,name,fn):
        try:
            result=fn()
            self.report["tests"][name]={"status":"PASS","details":result}
            print("PASS",name,flush=True)
        except Exception as e:
            self.report["tests"][name]={"status":"FAIL","error":f"{type(e).__name__}: {e}"}
            print("FAIL",name,repr(e),flush=True)
    def call(self,*args,cwd=None,expect=0):
        self.i+=1
        out=self.out/f"cmd-{self.i:03d}.out";err=out.with_suffix(".err")
        t=time.perf_counter();rss=[];peaks=[]
        with out.open("wb") as a,err.open("wb") as b:
            p=subprocess.Popen([self.binary,*map(str,args)],cwd=cwd or self.board,env=self.env,stdout=a,stderr=b)
            end=t+90
            try:
                while p.poll() is None:
                    m=mem_sample(p.pid)
                    if m.get("rss_bytes") is not None:rss.append(m["rss_bytes"])
                    if m.get("os_peak_rss_bytes") is not None:peaks.append(m["os_peak_rss_bytes"])
                    if time.perf_counter()>end:raise TimeoutError(args)
                    time.sleep(.005)
                elapsed=(time.perf_counter()-t)*1000
            finally:
                if p.poll() is None:p.kill();p.wait()
        assert p.returncode==expect,(args,p.returncode,err.read_text(errors="replace")[-2000:])
        return out.read_text(encoding="utf8",errors="replace"),dict(elapsed_ms=elapsed,sampled_rss_bytes=max(rss) if rss else None,observed_os_peak_bytes=max(peaks) if peaks else None,log=out.name)
    def inspect(self,page):
        stdout,m=self.call("inspect",page,"--selector","#title")
        obj=json.loads(stdout)
        assert obj["total"]==1 and len(obj["elements"])==1
        assert not obj["overflows"] and not obj["netFailures"], (obj["overflows"],obj["netFailures"])
        return {"elements":obj["total"],"path":obj["file"]}
    def shot(self,page,name):
        path=self.out/name
        _,m=self.call("shot",page,"-o",path)
        return dict(png_meta(path.read_bytes(),(W,H)),**m)
    def patch(self):
        before=self.page.read_bytes()
        self.call("patch",self.page,"--selector","#title","--text","Native QA changed","--dry-run")
        assert self.page.read_bytes()==before,"dry run mutated source"
        self.call("patch",self.page,"--selector","#title","--text","Native QA changed")
        expected=before.replace(b"Napkin native QA",b"Native QA changed",1)
        assert expected != before and self.page.read_bytes()==expected, "patch modified unrelated source"
        old=(self.out/"initial.png").read_bytes()
        after=self.shot(self.page,"patched.png")
        assert after["sha256"]!=sha(old),"edited image did not change"
        return after
    def pdf(self):
        path=self.out/"deck.pdf"
        _,m=self.call("pdf",self.board,"-o",path)
        b=path.read_bytes(); assert b.startswith(b"%PDF-"),"not PDF"
        n=len(re.findall(rb"/Type\s*/Page\b",b))
        assert n==3,("page count",n)
        return dict(bytes=len(b),pages=n,sha256=sha(b),**m)
    def reparse_fixture(self, kind):
        # Explicitly selected synthetic files only. Outside is a sibling of the board,
        # not a user directory. Windows Blood .23 can't CREATE symlinks itself;
        # use the real host filesystem and require successful reparse creation.
        root=self.out/("qa-reparse-"+kind)
        board=root/"board"; board.mkdir(parents=True)
        outside=root/"outside"; outside.mkdir()
        secret=outside/"secret.html"
        original=b"<!doctype html><h1 id=title>Synthetic outside fixture</h1>"
        secret.write_bytes(original)
        page=board/"page.html"
        if kind=="junction":
            link=board/"outside-link"
            env=dict(self.env,NAPKIN_QA_LINK=str(link),NAPKIN_QA_TARGET=str(outside))
            cmd=["pwsh","-NoProfile","-NonInteractive","-Command",
                 "New-Item -ItemType Junction -Path $env:NAPKIN_QA_LINK -Target $env:NAPKIN_QA_TARGET -ErrorAction Stop | Out-Null"]
            subprocess.run(cmd,env=env,check=True,capture_output=True,timeout=30)
            assert link.is_junction() and link.resolve()==outside.resolve(),"junction not created"
            framed="outside-link/secret.html"
        elif kind=="file-symlink":
            link=board/"outside-link.html"
            # If the runner lacks symlink privilege, report FAIL rather than quietly
            # downgrading the security proof to non-symlink lexical checks.
            os.symlink(secret,link,target_is_directory=False)
            assert link.is_symlink() and link.resolve()==secret.resolve(),"file symlink not created"
            framed=link.name
        else:raise ValueError(kind)
        page.write_text('<!doctype html><h1 id=title>Inside fixture</h1><iframe src="'+framed+'"></iframe><iframe src="'+secret.as_uri()+'"></iframe>',encoding="utf8",newline="\n")
        stdout,_=self.call("inspect",page,"--selector","#title",cwd=board)
        obj=json.loads(stdout)
        failures=obj["netFailures"]
        assert len(failures)==2 and all("only files in the folder" in x["reason"] for x in failures),failures
        assert secret.read_bytes()==original,"inspect mutated outside fixture"
        proof={"reparse_created":kind,"canonical_outside_refused":len(failures)}
        if kind=="junction":
            # Directory junctions must not become additional watched/discovered artboards.
            pdf=self.out/"junction-discovery.pdf"
            self.call("pdf",board,"-o",pdf,cwd=board)
            pages=len(re.findall(rb"/Type\s*/Page\b",pdf.read_bytes()))
            assert pages==1,("directory junction traversed",pages)
            proof["discovered_pdf_pages"]=pages
        else:
            # A file symlink is deliberately selected by the caller: the documented
            # atomic writer replaces its target, not the symlink itself.
            self.call("patch",link,"--selector","#title","--text","Synthetic edited target",cwd=board)
            expected=original.replace(b"Synthetic outside fixture",b"Synthetic edited target")
            assert link.is_symlink() and link.resolve()==secret.resolve() and secret.read_bytes()==expected
            proof["atomic_selected_link_target_replaced"]=True
        return proof
    def benchmark(self,rounds):
        values=[];peaks=[];shas=set()
        for i in range(rounds):
            m=self.shot(self.page,f"bench-{i:02d}.png")
            values.append(m["elapsed_ms"]);peaks.append(m["observed_os_peak_bytes"]);shas.add(m["sha256"])
        assert len(shas)==1,"identical repeated shots differ"
        self.report["measurements"]["fresh_process_shot"]=dict(summary(values),observed_os_peak_bytes=peaks,fixture_size=[W,H],includes_process_start=True)
        return self.report["measurements"]["fresh_process_shot"]
    def server_mcp(self,rounds):
        port=freeport(); root=f"http://127.0.0.1:{port}"
        with (self.out/"serve.log").open("wb") as log:
            p=subprocess.Popen([self.binary,"serve",str(self.board),"--host","127.0.0.1","--port",str(port)],env=self.env,stdout=log,stderr=log)
            try:
                deadline=time.monotonic()+30
                while time.monotonic()<deadline:
                    assert p.poll() is None,"server exited"
                    try:
                        with urllib.request.urlopen(root+"/health",timeout=1) as r:
                            if json.load(r).get("ok"):break
                    except (OSError,ValueError):time.sleep(.1)
                else:raise TimeoutError("server readiness")
                def api(op,body):
                    req=urllib.request.Request(root+"/api/"+op,json.dumps(body).encode(),{"Content-Type":"application/json","X-Canvas-Agent":"QA"},method="POST")
                    with urllib.request.urlopen(req,timeout=30) as r:return json.load(r)
                listed=api("artboard.list",{})
                assert len(listed["artboards"])==3
                card=next((x.get("cardId") or x.get("code") for x in listed["artboards"] if x["relPath"].endswith("01-card.html")),None)
                if not card:
                    opened=api("artboard.open",{"path":"01-card.html"})
                    card=opened.get("cardId") or opened.get("id") or opened.get("code")
                assert card,listed
                def shot_api():
                    t=time.perf_counter()
                    result=api("artboard.shot",{"cardId":card,"scale":1})
                    assert not result["overflows"] and not result["netFailures"],result
                    data=base64.b64decode(result["pngBase64"].split(",")[-1],validate=True)
                    return (time.perf_counter()-t)*1000,data
                cold,d=shot_api();png_meta(d,(W,H))
                times=[];hashes=set()
                for _ in range(rounds):
                    t,d=shot_api();times.append(t);hashes.add(sha(d))
                assert len(hashes)==1,"warm shots not equivalent"
                self.report["measurements"]["warm_server_shot"]=dict(summary(times),first_request_ms=cold,server_memory=mem_sample(p.pid),linux_pss_bytes=Linux_pss(p.pid),includes_http_json_png_decode=True)
                with (self.out/"mcp-stderr.log").open("wb") as err:
                    mcp=subprocess.Popen([self.binary,"mcp","--url",root,"--agent","QA"],env=self.env,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=err,text=True,encoding="utf8")
                    q=queue.Queue()
                    def reader():
                        for ln in mcp.stdout:q.put(ln)
                    threading.Thread(target=reader,daemon=True).start()
                    def rpc(id,method,params=None):
                        obj=dict(jsonrpc="2.0",method=method)
                        if id is not None:obj["id"]=id
                        if params is not None:obj["params"]=params
                        mcp.stdin.write(json.dumps(obj)+"\n");mcp.stdin.flush()
                        if id is None:return
                        deadline=time.monotonic()+25
                        while time.monotonic()<deadline:
                            line=q.get(timeout=max(.01,deadline-time.monotonic()))
                            answer=json.loads(line)
                            if answer.get("id")!=id:continue
                            assert "error" not in answer,answer
                            return answer["result"]
                        raise TimeoutError(method)
                    try:
                        init=rpc(1,"initialize",{"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"napkin-qa","version":"1"}})
                        assert init["serverInfo"]["name"]=="napkin-canvas",init
                        rpc(None,"notifications/initialized")
                        tools={x["name"] for x in rpc(2,"tools/list")["tools"]}
                        assert {"artboard_list","artboard_inspect","artboard_patch","artboard_shot","file_read","export_pdf"}<=tools
                        result=rpc(3,"tools/call",{"name":"artboard_list","arguments":{}})
                        assert not result.get("isError",False),result
                        assert "01-card.html" in json.dumps(result),result
                        read=rpc(4,"tools/call",{"name":"file_read","arguments":{"path":"01-card.html"}})
                        assert not read.get("isError",False) and "Native QA changed" in json.dumps(read),read
                        return dict(discovered=len(listed["artboards"]),mcp_tools=len(tools),warm=self.report["measurements"]["warm_server_shot"])
                    finally:
                        mcp.stdin.close()
                        try:mcp.wait(5)
                        except subprocess.TimeoutExpired:mcp.kill();mcp.wait()
            finally:
                # Stop only the exact spawned isolated process, not another user's napkin.
                if p.poll() is None:p.terminate()
                try:p.wait(10)
                except subprocess.TimeoutExpired:p.kill();p.wait()
    def gui(self,mode,count,require_d3d,baseline):
        # The absolute file URI embedded in card 2 and the title must match across processes.
        board=self.out/"GUI"
        label=("baseline-" if baseline else "")+mode
        fixture(board,count)
        fixture_hash=digest({p.relative_to(board).as_posix():sha(p.read_bytes()) for p in board.rglob("*") if p.is_file()})
        try:
            return self.run_gui(mode,count,require_d3d,baseline,board,label,fixture_hash)
        finally:
            board.rename(self.out/f"GUI-{label}")

    def run_gui(self,mode,count,require_d3d,baseline,board,label,fixture_hash):
        import ctypes as C
        from ctypes import wintypes as T
        assert sys.platform=="win32","GUI proof requires Windows"
        u=C.WinDLL("user32",use_last_error=True)
        u.GetWindowThreadProcessId.argtypes=[T.HWND,C.POINTER(T.DWORD)]
        u.IsWindowVisible.argtypes=[T.HWND]
        u.GetWindowRect.argtypes=[T.HWND,C.POINTER(T.RECT)]
        u.GetDpiForWindow.argtypes=[T.HWND];u.GetDpiForWindow.restype=T.UINT
        u.SetWindowPos.argtypes=[T.HWND,T.HWND,C.c_int,C.c_int,C.c_int,C.c_int,T.UINT]
        u.PostMessageW.argtypes=[T.HWND,T.UINT,T.WPARAM,T.LPARAM]
        port=freeport();qa=freeport()
        while port==qa:qa=freeport()
        env=dict(self.env,NAPKIN_QA_SOCK=f"127.0.0.1:{qa}",NAPKIN_HOME=str(self.out/f"gui-home-{label}"),NAPKIN_DATA_DIR=str(self.out/f"gui-data-{label}"))
        if mode!="default":env["NAPKIN_GPU"]=mode
        def ask(**cmd):
            with socket.create_connection(("127.0.0.1",qa),timeout=30) as s:
                s.sendall(json.dumps(cmd).encode()+b"\n")
                f=s.makefile("rb");line=f.readline(16*1024*1024); f.close()
                assert line,"no QA reply"
                answer=json.loads(line)
                assert answer.get("ok"),answer
                return answer
        log_path=self.out/f"gui-{label}.log"
        with log_path.open("wb") as log:
            p=subprocess.Popen([baseline or self.binary,"open",str(board),"--port",str(port),"--dark"],env=env,stdout=log,stderr=log)
            hwnd=0
            try:
                deadline=time.monotonic()+45
                while time.monotonic()<deadline:
                    assert p.poll() is None,"GUI process exited"
                    try:state=ask(op="state")
                    except (OSError,ValueError,AssertionError):time.sleep(.2);continue
                    if state.get("screen")=="board" and len(state.get("cards",[]))>=count:break
                    time.sleep(.1)
                else:raise TimeoutError("native board readiness")
                owned=state["window_id"]; pid=T.DWORD()
                u.GetWindowThreadProcessId(owned,C.byref(pid))
                assert owned and pid.value==p.pid and u.IsWindowVisible(owned),"not owned visible native Win32 window"
                hwnd=owned
                dpi=u.GetDpiForWindow(hwnd);assert dpi>=96
                sizes=[]
                for width,height in ((1024,768),(900,620),(1150,800)):
                    assert u.SetWindowPos(hwnd,0,0,0,width,height,0x16)
                    time.sleep(.3);now=ask(op="state")
                    sizes.append(now["viewport"])
                assert len({tuple(x) for x in sizes})>=2,"native resize didn't change viewport"
                trace=wheel_trace()
                ask(op="shortcut",key="1",shift=True)
                settle(ask)
                for cmd in trace[:10]:
                    ask(**cmd)
                ask(op="shortcut",key="1",shift=True)
                state=settle(ask)
                cameras=[state["camera"]]
                times=[];frames=[];memory=[mem_sample(p.pid)]
                for cmd in trace:
                    t=time.perf_counter()
                    state=ask(**cmd)
                    times.append((time.perf_counter()-t)*1000)
                    frames.append(state["frame"])
                    cameras.append(state["camera"])
                    memory.append(mem_sample(p.pid))
                assert cameras[0]!=cameras[1] and cameras[1]["z"]!=cameras[2]["z"],"pan or zoom missing"
                assert frames[-1]["shown"]>frames[0]["shown"],"frames stopped"
                assert all(m.get("rss_bytes") and m.get("os_peak_rss_bytes") for m in memory),"working set unavailable"
                by_cpu,adapter=renderer(mode,frames,log_path.read_text(encoding="utf8",errors="replace"),require_d3d,baseline)
                ask(op="shortcut",key="1",shift=True)
                state=settle(ask)
                assert state["theme"]=="dark" and len(state["cards"])==count
                screenshot=capture_owned(hwnd,p.pid,self.out/f"gui-{label}.png")
                result=dict(mode=mode,by_cpu=by_cpu,d3d_adapter=adapter,viewport=state["viewport"],
                            dpi=dpi,resize_viewports=sizes,board_cards=count,fixture_sha256=fixture_hash,
                            trace_sha256=digest(trace),camera_sha256=digest(cameras),warmup_commands=10,
                            qa_roundtrip=summary(times),draw_instrumentation=summary([f["drawMs"] for f in frames]),
                            acquire=summary([f["acquireMs"] for f in frames]),
                            rss_bytes=[m["rss_bytes"] for m in memory],
                            observed_os_peak_bytes=max(m["os_peak_rss_bytes"] for m in memory),
                            max_texture_mb=max(f["textureMb"] for f in frames),window_screenshot=screenshot,
                            limitations=["QA roundtrip includes transport, scheduling and rendering",
                                         "drawMs excludes Present. Neither metric establishes display FPS or physical hardware performance",
                                         "Adapter metadata describes this process only. No physical input, monitor move or device-loss proof"])
                if not baseline and mode=="default":
                    def light():
                        assert ask(op="shortcut",key="l",primary=True,shift=True)["theme"]=="light"
                        settle(ask)
                        shot=capture_owned(hwnd,p.pid,self.out/"gui-light.png")
                        assert shot["sha256"]!=screenshot["sha256"],"theme did not repaint"
                        return shot
                    def post_keys():
                        # A stuck spacebar would pan instead of hitting the heading below.
                        for vk,scan in ((0x20,0x39),(0x09,0x0F)):
                            assert u.PostMessageW(hwnd,0x100,vk,(scan<<16)|1)
                            assert u.PostMessageW(hwnd,0x101,vk,(scan<<16)|0xC0000001)
                    self.test("native_light_theme",light)
                    self.test("native_editor",lambda:editor_workflow(ask,post_keys,board,self.out,lambda path:capture_owned(hwnd,p.pid,path)))
                return result
            finally:
                if hwnd and p.poll() is None:u.PostMessageW(hwnd,0x10,0,0)
                elif p.poll() is None:p.terminate()
                try:
                    rc=p.wait(10)
                    if hwnd and rc!=0:raise RuntimeError(f"native close exit {rc}")
                except subprocess.TimeoutExpired:
                    p.kill();p.wait()
                    raise RuntimeError("native WM_CLOSE failed, isolated child forcibly stopped")

def fixture_samples(rows):
    # Check for the fixture itself, even on a light canvas. Allow small rounding errors.
    colors=(bytes.fromhex("f5f2e8"),bytes.fromhex("4965b5"))
    hits=[0,0]
    for y in range(60,len(rows)-40,4):
        row=rows[y]
        for i in range(3*40,len(row)-3*40,12):
            for k,color in enumerate(colors):
                if abs(row[i]-color[0])<=3 and abs(row[i+1]-color[1])<=3 and abs(row[i+2]-color[2])<=3:
                    hits[k]+=1
    assert hits[0]>=40 and hits[1]>=4,("missing artboard background or blue mark",hits)
    return dict(cream=hits[0],blue=hits[1])

def capture_owned(hwnd,pid,path):
    """Only capture the synthetic, owned window. No desktop-wide capture."""
    import ctypes as C
    from ctypes import wintypes as T
    u=C.WinDLL("user32",use_last_error=True);g=C.WinDLL("gdi32",use_last_error=True)
    u.GetWindowThreadProcessId.argtypes=[T.HWND,C.POINTER(T.DWORD)]
    held=T.DWORD();u.GetWindowThreadProcessId(hwnd,C.byref(held));assert held.value==pid
    u.GetWindowRect.argtypes=[T.HWND,C.POINTER(T.RECT)];u.GetWindowDC.argtypes=[T.HWND];u.GetWindowDC.restype=T.HDC
    u.ReleaseDC.argtypes=[T.HWND,T.HDC];u.PrintWindow.argtypes=[T.HWND,T.HDC,T.UINT]
    g.CreateCompatibleDC.argtypes=[T.HDC];g.CreateCompatibleDC.restype=T.HDC
    g.CreateCompatibleBitmap.argtypes=[T.HDC,C.c_int,C.c_int];g.CreateCompatibleBitmap.restype=T.HBITMAP
    g.SelectObject.argtypes=[T.HDC,T.HGDIOBJ];g.SelectObject.restype=T.HGDIOBJ
    g.DeleteObject.argtypes=[T.HGDIOBJ];g.DeleteDC.argtypes=[T.HDC]
    g.GetDIBits.argtypes=[T.HDC,T.HBITMAP,T.UINT,T.UINT,C.c_void_p,C.c_void_p,T.UINT]
    rect=T.RECT();assert u.GetWindowRect(hwnd,C.byref(rect))
    w,h=rect.right-rect.left,rect.bottom-rect.top
    assert 200<=w<=4096 and 150<=h<=4096,(w,h)
    dc=u.GetWindowDC(hwnd);mem=g.CreateCompatibleDC(dc);bmp=g.CreateCompatibleBitmap(dc,w,h)
    assert dc and mem and bmp
    old=g.SelectObject(mem,bmp)
    try:
        assert u.PrintWindow(hwnd,mem,2),"PrintWindow did not capture owned window"
        g.SelectObject(mem,old);old=None
        # 40-byte BITMAPINFOHEADER, negative height produces top-down BGRA.
        info=C.create_string_buffer(struct.pack("<IiiHHIIiiII",40,w,-h,1,32,0,0,0,0,0,0))
        data=C.create_string_buffer(w*h*4)
        assert g.GetDIBits(mem,bmp,0,h,data,info,0)==h
        b=data.raw
        rows=[]
        for y in range(h):
            raw=b[y*w*4:(y+1)*w*4]
            row=bytearray(w*3);row[0::3]=raw[2::4];row[1::3]=raw[1::4];row[2::3]=raw[0::4];rows.append(bytes(row))
        distinct={row[i:i+3] for row in rows[::max(1,h//64)] for i in range(0,len(row),3*max(1,w//64))}
        center=[row[i:i+3] for row in rows[max(45,h//8):h-max(25,h//12):max(1,h//64)] for i in range(3*(w//12),3*(w-w//12),3*max(1,w//64))]
        light=sum(1 for color in center if min(color)>160)
        assert len(set(center))>=12 and light>=12,"blank/dark or titlebar-only screenshot; no artboard visual proof"
        out=png_rgb(w,h,rows);path.write_bytes(out)
        return dict(png_meta(out,(w,h)),fixture_samples=fixture_samples(rows),sampled_colors=len(distinct),interior_light_samples=light,method="PrintWindow only, exact owned HWND")
    finally:
        if old:g.SelectObject(mem,old)
        g.DeleteObject(bmp);g.DeleteDC(mem);u.ReleaseDC(hwnd,dc)

def main():
    if not __debug__:raise SystemExit("QA requires Python assertions. Remove -O or PYTHONOPTIMIZE.")
    ap=argparse.ArgumentParser()
    ap.add_argument("--baseline",help="pre-change Windows executable for same-host GUI comparisons")
    ap.add_argument("--binary");ap.add_argument("--out");ap.add_argument("--rounds",type=int,default=12)
    ap.add_argument("--gui",action="store_true");ap.add_argument("--gui-count",type=int,default=20)
    ap.add_argument("--require-d3d",action="store_true");ap.add_argument("--self-test",action="store_true")
    a=ap.parse_args()
    if a.self_test:
        b=png_rgb(2,2,[b"\x01\x02\x03"*2]*2)
        assert png_meta(b,(2,2))["bytes"]==len(b)
        assert summary(list(range(1,21)))["p95_ms"]==19
        try:png_meta(b[:30]+bytes([b[30]^1])+b[31:]);raise AssertionError("corruption not detected")
        except AssertionError as e:assert str(e)!="corruption not detected"
        def rejects(check):
            try:check()
            except AssertionError:return
            raise AssertionError("invalid evidence accepted")
        trace=wheel_trace()
        assert len(trace)==120 and sum(c["zoom"] for c in trace)==80
        times=summary(range(120,0,-1))
        assert (times["p50_ms"],times["p95_ms"],times["p99_ms"])==(60.5,114,119)
        warp=dict(driver="hardware",kind="warp",description="Basic Render Driver",vendor_id=0x1414,device_id=0x8c,
                  flags=2,feature_level=0xb000,policy="cpu")
        auto="NAPKIN_D3D "+json.dumps(warp)
        forced="NAPKIN_D3D "+json.dumps(dict(warp,policy="d3d"))
        cpu=[dict(byCpu=True)]
        gpu=[dict(byCpu=False)]
        assert renderer("default",cpu,auto,True,False)==(True,warp)
        assert renderer("d3d",gpu,forced,True,False)[0] is False
        assert renderer("refuse",cpu,forced+"\nframes in a row: 3",True,False)[0]
        assert renderer("default",gpu,"",True,True)==(False,None)
        rejects(lambda:renderer("d3d",gpu+cpu,forced,True,False))
        rejects(lambda:renderer("default",gpu,auto,True,False))
        rejects(lambda:renderer("default",gpu,"",True,False))
        rejects(lambda:renderer("refuse",cpu,forced,True,False))
        sample=dict(fixture_sha256="abc",trace_sha256=digest(trace),camera_sha256="cam",viewport=[800,600],
                    dpi=96,board_cards=20,mode="default",by_cpu=False,observed_os_peak_bytes=1000,
                    qa_roundtrip=times,draw_instrumentation=times,acquire=times)
        assert compare(sample,dict(sample,observed_os_peak_bytes=900))["observed_os_peak_bytes"]["change_percent"]==-10
        rejects(lambda:compare(sample,dict(sample,camera_sha256="different")))
        rejects(lambda:compare(sample,dict(sample,fixture_sha256="different")))
        rejects(lambda:fixture_samples([bytes.fromhex("f5f2e8")*240]*200))
        assert fixture_samples([(bytes.fromhex("f5f2e8")*120+bytes.fromhex("4965b5")*120)]*200)["blue"]>4
        print("QA helper self-tests PASS");return
    if not a.binary or not a.out:ap.error("--binary and --out are required")
    if not 3<=a.rounds<=100 or not 3<=a.gui_count<=200:ap.error("invalid benchmark count")
    if (a.require_d3d or a.baseline) and not a.gui:ap.error("--baseline and --require-d3d need --gui")
    if a.baseline:a.baseline=str(pathlib.Path(a.baseline).resolve(strict=True))
    r=Runner(a)
    r.test("cli_help",lambda:r.call("--help")[1])
    r.test("absolute_path_inspect",lambda:r.inspect(r.page))
    r.test("relative_path_inspect",lambda:r.inspect("01-card.html"))
    r.test("absolute_file_uri_asset_inspect",lambda:r.inspect(r.board/"02-card.html"))
    if sys.platform=="win32":
        r.test("forward_slash_drive_path",lambda:r.inspect(r.page.as_posix()))
    else:r.report["tests"]["forward_slash_drive_path"]={"status":"SKIP","why":"not Windows"}
    r.test("render_png",lambda:r.shot(r.page,"initial.png"))
    r.test("atomic_patch_dry_run_and_render",r.patch)
    r.test("pdf_three_pages",r.pdf)
    r.test("repeat_process_benchmark",lambda:r.benchmark(a.rounds))
    r.test("loopback_server_and_mcp",lambda:r.server_mcp(a.rounds))
    if sys.platform=="win32":
        r.test("native_directory_junction_boundary",lambda:r.reparse_fixture("junction"))
        r.test("native_file_symlink_boundary_and_atomic_write",lambda:r.reparse_fixture("file-symlink"))
    else:
        for name in ("native_directory_junction_boundary","native_file_symlink_boundary_and_atomic_write"):
            r.report["tests"][name]={"status":"SKIP","why":"not Windows; native Windows reparse point proof required"}
    if a.gui:
        modes=("default","d3d","cpu","refuse")
        r.report["gui_order"]=[]
        if a.baseline:
            r.report["baseline_sha256"]=sha(pathlib.Path(a.baseline).read_bytes())
        for i,mode in enumerate(modes):
            paired=a.baseline and mode!="refuse"
            order=(True,False) if i%2==0 else (False,True)
            for baseline in (order if paired else (False,)):
                label=("baseline_" if baseline else "")+"native_gui_"+mode
                r.report["gui_order"].append(label)
                r.test(label,lambda:r.gui(mode,a.gui_count,a.require_d3d,a.baseline if baseline else None))
            if paired:
                before,after=[r.report["tests"][prefix+"native_gui_"+mode] for prefix in ("baseline_","")]
                if before["status"]==after["status"]=="PASS":
                    r.test("compare_"+mode,lambda:compare(before["details"],after["details"]))
    else:r.report["tests"]["native_gui"]={"status":"SKIP","why":"not explicitly requested; native isolated Windows desktop required"}
    r.report["failures"]=[k for k,v in r.report["tests"].items() if v["status"]=="FAIL"]
    (r.out/"report.json").write_text(json.dumps(r.report,indent=2,ensure_ascii=False),encoding="utf8")
    print("Report:",r.out/"report.json","Failures:",r.report["failures"])
    if r.report["failures"]:sys.exit(1)
if __name__=="__main__":main()
