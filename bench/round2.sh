#!/bin/bash
# round2.sh patch_json label
PATCH=$1; LABEL=$2
curl -s -m 5 -X PATCH http://127.0.0.1:8788/api/instances/qwen3-8-fn-nvfp4-dq8 -H 'Content-Type: application/json' -d "$PATCH" >/dev/null
curl -s -m 5 -X POST http://127.0.0.1:8788/api/instances/qwen3-8-fn-nvfp4-dq8/stop >/dev/null
for i in $(seq 1 30); do sleep 2; P=$(pgrep -f "bin/basalt --serve --model.*Qwen3.8-FN" | head -1); [ -z "$P" ] && break; done
for i in $(seq 1 20); do sleep 2; A=$(awk '/MemAvailable/{print $2}' /proc/meminfo); [ "$A" -gt 12000000 ] && break; done
curl -s -m 10 -X POST http://127.0.0.1:8788/api/instances/qwen3-8-fn-nvfp4-dq8/start >/dev/null
for i in $(seq 1 75); do sleep 4; S=$(curl -s -m 3 -o /dev/null -w "%{http_code}" http://127.0.0.1:8093/health); [ "$S" = "200" ] && break; done
sleep 6
python3 - "$LABEL" <<'PY'
import json,urllib.request,statistics,sys,time
label=sys.argv[1]
def call(prompt,mt):
    body=json.dumps({"model":"x","stream":False,"max_tokens":mt,"messages":[{"role":"user","content":prompt}]}).encode()
    req=urllib.request.Request("http://127.0.0.1:8093/v1/chat/completions",data=body,headers={"Content-Type":"application/json"})
    t0=time.time(); v=json.load(urllib.request.urlopen(req,timeout=300)); el=time.time()-t0
    tm=v.get("timings",{})
    return tm, el
short="解释一下 MoE 专家分层与 SSD 流式读取为什么能跑千亿参数，两百字。"
long="本机推理引擎预填优化指南：批大小、量化、KV缓存与草稿模型的综合说明，专家分层与SSD流式读取的实测数据与调优方法。"*120
tm,el=call(long,8)
ttft=tm.get("prompt_n",0) and el
pre=tm.get("prompt_per_second",0)
dec=[]
for i in range(4): dec.append(call(short,256)[0].get("predicted_per_second",0))
print(f"{label}: decode {statistics.median(dec):.1f} | prefill {pre:.0f} | first-call wall {el:.1f}s")
PY
