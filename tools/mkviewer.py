#!/usr/bin/env python3
"""Generate a single-file HTML code browser for the project. Usage: mkviewer.py <repo> <out.html> [status text]"""
import html, json, os, sys, time

repo, out = sys.argv[1], sys.argv[2]
status = sys.argv[3] if len(sys.argv) > 3 else ""
EXT = {".c", ".h", ".S", ".ld", ".md", ".py", ".sh", ".txt", ".asm", ".mk"}
files = []
for root, dirs, names in os.walk(repo):
    dirs[:] = sorted(d for d in dirs if not d.startswith(".") and d not in ("build", "third_party"))
    for n in sorted(names):
        p = os.path.join(root, n)
        if os.path.splitext(n)[1] in EXT or n == "Makefile":
            try:
                text = open(p, encoding="utf-8", errors="replace").read()
            except OSError:
                continue
            if len(text) > 400_000:
                continue
            files.append({"path": os.path.relpath(p, repo), "text": text, "mtime": os.path.getmtime(p)})
log = ""
for cand in sys.argv[4:]:
    if os.path.exists(cand):
        log = open(cand, encoding="utf-8", errors="replace").read()[-20000:]
        break
data = json.dumps({"files": files, "status": status, "log": log,
                   "generated": time.strftime("%Y-%m-%d %H:%M UTC", time.gmtime())}).replace("</", "<\\/")
page = r"""<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>kern36 - live source</title>
<style>
:root{--bg:#fbfaf7;--panel:#f1efe9;--line:#dcd8cd;--ink:#22201b;--dim:#7a7568;--acc:#b4441c;--kw:#8a3ea1;--str:#2f7a3d;--com:#8b8676;--num:#1d63a8;--pp:#a5571a}
@media(prefers-color-scheme:dark){:root{--bg:#17181a;--panel:#1f2124;--line:#33363b;--ink:#e4e2dc;--dim:#8e8b83;--acc:#ff8a5c;--kw:#c792ea;--str:#9ccc85;--com:#70757d;--num:#7fb6f0;--pp:#e0a36a}}
*{box-sizing:border-box}html,body{height:100%;margin:0}
body{background:var(--bg);color:var(--ink);font:14px/1.45 system-ui,sans-serif;display:grid;grid-template-rows:auto 1fr;grid-template-columns:270px 1fr}
header{grid-column:1/3;padding:10px 16px;border-bottom:1px solid var(--line);display:flex;gap:18px;align-items:baseline;flex-wrap:wrap}
header h1{font-size:16px;margin:0}header .s{color:var(--dim);font-size:13px}header .st{color:var(--acc);font-size:13px}
nav{overflow:auto;border-right:1px solid var(--line);background:var(--panel);padding:8px 0}
nav .dir{padding:6px 14px 2px;color:var(--dim);font-size:11px;text-transform:uppercase;letter-spacing:.06em}
nav button{display:flex;justify-content:space-between;gap:8px;width:100%;text-align:left;background:none;border:0;color:inherit;font:13px ui-monospace,Menlo,Consolas,monospace;padding:3px 14px 3px 22px;cursor:pointer}
nav button:hover{background:var(--line)}nav button.on{background:var(--acc);color:#fff}
nav button small{color:var(--dim);font-size:11px}nav button.on small{color:#fff}
nav .new{color:var(--acc)}
main{overflow:auto;min-width:0}
.bar{position:sticky;top:0;background:var(--bg);border-bottom:1px solid var(--line);padding:8px 16px;font:13px ui-monospace,Menlo,monospace;display:flex;justify-content:space-between;z-index:1}
pre{margin:0;padding:12px 0;font:12.5px/1.5 ui-monospace,Menlo,Consolas,monospace;tab-size:4;counter-reset:l}
pre span.l{display:block;padding:0 16px 0 0;white-space:pre}
pre span.l::before{counter-increment:l;content:counter(l);display:inline-block;width:52px;padding-right:14px;text-align:right;color:var(--dim);user-select:none}
.kw{color:var(--kw)}.str{color:var(--str)}.com{color:var(--com);font-style:italic}.num{color:var(--num)}.pp{color:var(--pp)}
@media(max-width:700px){body{grid-template-columns:1fr;grid-template-rows:auto 180px 1fr}header{grid-column:1}nav{border-right:0;border-bottom:1px solid var(--line)}}
</style></head><body>
<header><h1>kern36</h1><span class="s" id="sum"></span><span class="st" id="st"></span></header>
<nav id="nav"></nav><main><div class="bar"><span id="fn"></span><span id="fi" style="color:var(--dim)"></span></div><pre id="code"></pre></main>
<script id="d" type="application/json">__DATA__</script>
<script>
const D=JSON.parse(document.getElementById('d').textContent);
if(D.log)D.files.unshift({path:'(latest QEMU boot log)',text:D.log,mtime:0,log:1});
const esc=s=>s.replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;');
const KW=/\b(static|inline|const|volatile|struct|union|enum|typedef|void|char|short|int|long|unsigned|signed|if|else|for|while|do|switch|case|default|break|continue|return|goto|sizeof|extern|uint8_t|uint16_t|uint32_t|uint64_t|int8_t|int16_t|int32_t|int64_t|size_t|uintptr_t|bool|NULL)\b/g;
function hl(text,path){
  if(!/\.(c|h|S|ld)$/.test(path))return esc(text);
  const re=/(\/\*[\s\S]*?\*\/|\/\/[^\n]*)|("(?:\\.|[^"\\\n])*"|'(?:\\.|[^'\\\n])+')|(^[ \t]*#[ \t]*\w+)|(\b0[xX][0-9a-fA-F]+[uUlL]*\b|\b\d+[uUlL]*\b)/gm;
  let out='',last=0,m;
  const plain=s=>esc(s).replace(KW,'<span class="kw">$1</span>');
  while((m=re.exec(text))){out+=plain(text.slice(last,m.index));
    const c=m[1]?'com':m[2]?'str':m[3]?'pp':'num';
    out+=esc(m[0]).split('\n').map(x=>'<span class="'+c+'">'+x+'</span>').join('\n');last=re.lastIndex}
  return out+plain(text.slice(last));
}
const newest=Math.max(...D.files.map(f=>f.mtime));
const lines=D.files.filter(f=>!f.log).reduce((a,f)=>a+f.text.split('\n').length,0);
document.getElementById('sum').textContent=D.files.filter(f=>!f.log).length+' files, '+lines.toLocaleString()+' lines. Snapshot '+D.generated;
document.getElementById('st').textContent=D.status;
const nav=document.getElementById('nav');let cur=null,lastDir=null;
D.files.forEach((f,i)=>{const dir=f.path.includes('/')?f.path.slice(0,f.path.lastIndexOf('/')):'';
  if(dir!==lastDir){const d=document.createElement('div');d.className='dir';d.textContent=dir||'top level';nav.appendChild(d);lastDir=dir}
  const b=document.createElement('button');const recent=!f.log&&newest-f.mtime<600;
  b.innerHTML='<span'+(recent?' class="new"':'')+'>'+esc(f.path.slice(dir?dir.length+1:0))+(recent?' •':'')+'</span><small>'+f.text.split('\n').length+'</small>';
  b.onclick=()=>show(i);nav.appendChild(b);f.btn=b});
function show(i){const f=D.files[i];if(cur)cur.btn.classList.remove('on');cur=f;f.btn.classList.add('on');
  document.getElementById('fn').textContent=f.path;
  document.getElementById('fi').textContent=f.mtime?'edited '+new Date(f.mtime*1000).toISOString().slice(11,16)+' UTC':'';
  document.getElementById('code').innerHTML=hl(f.text,f.path).split('\n').map(l=>'<span class="l">'+(l||' ')+'</span>').join('');
  document.querySelector('main').scrollTop=0;
  try{sessionStorage.setItem('kern36-file',f.path)}catch(e){}}
let start=0;try{const p=sessionStorage.getItem('kern36-file');const k=D.files.findIndex(f=>f.path===p);if(k>=0)start=k}catch(e){}
if(!start){const k=D.files.findIndex(f=>f.path==='kernel/main.c');if(k>=0)start=k}
show(start);
</script></body></html>"""
os.makedirs(os.path.dirname(os.path.abspath(out)), exist_ok=True)
open(out, "w", encoding="utf-8").write(page.replace("__DATA__", data))
print(len(files), "files ->", out)
