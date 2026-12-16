#!/usr/bin/env python3
"""Create a layout schematic using rectangles compiled from the firmware policy.

Run from esp32/: python3 tools/muse/preview_dashboard.py
This is a visual layout schematic, not an LVGL screenshot. Example weather and
Token data are not live telemetry. The avatar animation is the actual renderer.
"""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = r'''
#include <stdio.h>
#include "muse_dashboard_layout.h"
int main(void) {
    muse_dashboard_layout_t d = muse_dashboard_layout(800, 480);
    printf("{\"avatar\":%d,\"ring\":%d", d.avatar_px, d.ring_px);
#define RECT(name) printf(",\"" #name "\":{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d}", d.name.x,d.name.y,d.name.w,d.name.h)
    RECT(weather); RECT(tokens); RECT(token_button); RECT(recorder);
    puts("}");
}
'''
HTML = '''<!doctype html>
<html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>ESP32 · 平衡三栏布局</title>
<style>
*{box-sizing:border-box}body{margin:0;background:#111823;color:#e2edf7;font:16px/1.5 system-ui,sans-serif;padding:28px}main{max-width:960px;margin:auto}h1{font-size:24px;margin:0 0 8px}p{font-size:14px;color:#91a8bd;margin:0 0 22px}.viewport{width:100%;overflow:hidden;border:1px solid #293b50;border-radius:20px;background:#000;box-shadow:0 20px 50px #0005}.screen{position:relative;width:800px;height:480px;background:#000;transform-origin:top left}.card{position:absolute;background:#111d2b;border:1px solid #263c52;border-radius:16px}.heading{position:absolute;left:12px;top:12px;color:#91a8bd;font-size:16px}.info{position:absolute;left:12px;top:40px;white-space:pre-line;font-size:16px;line-height:24px}.token-info{top:36px}.control{position:absolute;display:flex;align-items:center;justify-content:center;background:#20334a;border:1px solid #315269;border-radius:10px;font-size:16px;white-space:nowrap}.primary{background:#146b57;border:0}.disabled{color:#8392a4;background:#1b2a3a}.timer{position:absolute;left:16px;top:48px;font-size:24px;font-weight:600;font-variant-numeric:tabular-nums;line-height:30px;letter-spacing:1px}.hint{position:absolute;left:16px;right:16px;top:86px;font-size:16px;line-height:22px;color:#8edac1}.hero{position:absolute;width:320px;height:320px;left:240px;top:47px}.ring{position:absolute;border:3px solid #18344a;border-radius:50%;pointer-events:none}.status{position:absolute;top:20px;width:100%;text-align:center;color:#67c9ff;font-size:14px}.ready{position:absolute;top:47px;width:100%;text-align:center;font:bold 16px monospace;letter-spacing:2px;color:#67c9ff}.mode{left:100px;top:16px;width:124px;height:44px;border-radius:22px;background:#132d24;border:1px solid #286d52}.speaker{left:8px;top:8px;width:64px;height:64px;border-radius:50%;background:#1d233c;font-size:24px}.volume{right:20px;top:16px;width:160px;height:44px;border-radius:22px;background:#1d233c;justify-content:space-around}.talk{left:290px;top:422px;width:220px;height:42px;border-radius:21px;background:#0e2233;border:2px solid #1976d2}.caption{position:absolute;top:374px;left:272px;width:256px;text-align:center;color:#d8d2ff;font-size:16px}.detail{border-radius:16px;color:#67c9ff;font-size:16px}
.ready{top:40px}.viewport{max-width:802px;margin-inline:auto}
</style><main><h1>信息归左 · 人物居中 · 录音归右</h1>
<p>800×480 布局示意；卡片坐标来自实际固件布局文件。天气与用量为示例，最终字体和状态以开发板为准。</p>
<div class="viewport"><div class="screen">
<img class="hero" src="owner-gifs/idle.gif" alt="实际固件角色的待机动画">
<div class="ring"></div><div class="status">⌁</div><div class="ready">Aistone</div>
<div class="control speaker">◖))</div><div class="control mode">智能分流</div>
<div class="control volume"><span>−</span><span>65%</span><span>+</span></div>
<section class="card weather"><div class="heading">天气 / 时钟</div><div class="info">06:14<br>武汉 7度 晴</div></section>
<section class="card tokens"><div class="heading">Token 用量</div><div class="info token-info">11-19 Token 197.1万<br>OpenToken 含缓存 · 部分</div></section>
<div class="control detail">查看 Token 详情</div>
<section class="card recorder"><div class="heading" style="left:16px;top:16px">录音豆</div>
<div class="timer">00:00:00</div><div class="hint">点开始后持续录<br>点停止保存</div>
<div class="control primary">开始录音豆</div><div class="control disabled pause">暂停</div><div class="control disabled mark">标记重点</div></section>
<div class="caption">Aistone Ready</div><div class="control talk">短语音 按住说话</div>
</div></div>
<p style="margin-top:18px">天气与 Token 分卡；录音区扩大触摸目标；中央圆环缩小，底部短语音入口保留。</p>
<script>
const layout=__LAYOUT__;
function rect(selector,r){const e=document.querySelector(selector);Object.assign(e.style,{left:r.x+'px',top:r.y+'px',width:r.w+'px',height:r.h+'px'});}
rect('.weather',layout.weather);rect('.tokens',layout.tokens);rect('.recorder',layout.recorder);rect('.detail',layout.token_button);
rect('.ring',{x:(800-layout.ring)/2,y:(480-layout.ring)/2,w:layout.ring,h:layout.ring});
const r=layout.recorder,pad=16,half=(r.w-44)/2;
rect('.primary',{x:pad,y:r.h-144,w:r.w-32,h:48});
rect('.pause',{x:pad,y:r.h-72,w:half,h:44});rect('.mark',{x:pad+half+12,y:r.h-72,w:half,h:44});
function resize(){const v=document.querySelector('.viewport'),s=Math.min(1,(v.clientWidth-2)/800);document.querySelector('.screen').style.transform=`scale(${s})`;v.style.height=(480*s+2)+'px';}
window.addEventListener('resize',resize);resize();
</script></main></html>
'''


def main():
    with tempfile.TemporaryDirectory(dir=os.environ.get("PI_SCRATCH_DIR")) as directory:
        directory = Path(directory)
        src, exe = directory / "layout.c", directory / "layout"
        src.write_text(SOURCE)
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Werror",
                        "-I", str(ROOT / "components/muse"), str(src), "-o", str(exe)], check=True)
        layout = json.loads(subprocess.check_output([str(exe)], text=True))
    out = ROOT / "components/muse/avatar/dashboard-preview.html"
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(HTML.replace("__LAYOUT__", json.dumps(layout)), encoding="utf-8")
    print(out)
    print(json.dumps(layout, ensure_ascii=False))


if __name__ == "__main__":
    main()
