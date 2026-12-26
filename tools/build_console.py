# -*- coding: utf-8 -*-
"""把 console/ 下的 index.html + pdf.min.js + pdf.worker.min.js 打包成单文件 HTML，
写入 firmware/main/console.html（由固件 EMBED_TXTFILES 内嵌，作为 /console 页面提供）。

用法： python tools/build_console.py
修改 console/ 里的页面后运行本脚本，再重新编译固件即可。"""
import os, sys, hashlib

BASE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(BASE)
CONSOLE = os.path.join(ROOT, "console")
FW_CONSOLE = os.path.join(ROOT, "firmware", "main", "console.html")
OUT_OPT = os.path.join(ROOT, "prebuilt", "console.html")   # 可选：可直接用浏览器打开的离线单文件

def main():
    html = open(os.path.join(CONSOLE, "index.html"), encoding="utf-8").read()
    pdfjs = open(os.path.join(CONSOLE, "pdf.min.js"), encoding="utf-8").read()
    worker = open(os.path.join(CONSOLE, "pdf.worker.min.js"), encoding="utf-8").read()

    old_init = "  pdfjsLib.GlobalWorkerOptions.workerSrc = new URL('pdf.worker.min.js', location.href).href;"
    new_init = (
        "  try {\n"
        "    const ws = document.getElementById('pdfWorkerSrc').textContent;\n"
        "    pdfjsLib.GlobalWorkerOptions.workerSrc = URL.createObjectURL(new Blob([ws], {type:'text/javascript'}));\n"
        "  } catch (e) {\n"
        "    console.warn('worker blob failed, pdf.js will fallback to main thread', e);\n"
        "  }"
    )
    assert old_init in html, "index.html worker init block not found"
    html = html.replace(old_init, new_init)

    tag = '<script src="pdf.min.js"></script>'
    assert tag in html, "pdf.min.js script tag not found"
    inlined = ('<script>/* pdf.min.js inlined */\n' + pdfjs + '\n</script>\n'
               '<script type="text/plain" id="pdfWorkerSrc">\n' + worker + '\n</script>')
    html = html.replace(tag, inlined, 1)

    for out in (FW_CONSOLE, OUT_OPT):
        os.makedirs(os.path.dirname(out), exist_ok=True)
        with open(out, "w", encoding="utf-8", newline="\n") as f:
            f.write(html)
        print("written:", out)
    b = html.encode("utf-8")
    print("single-file bytes:", len(b), "sha256:", hashlib.sha256(b).hexdigest())

if __name__ == "__main__":
    main()
