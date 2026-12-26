# -*- coding: utf-8 -*-
"""可选工具：后台串口监控（读取 ESP32 日志，按关键字过滤并写入日志文件）。
依赖：pip install pyserial
用法： python tools/serial_monitor.py [端口 COM12] [秒数 3600]
日志： tools/serial_monitor.log"""
import sys, time, re, datetime, os
import serial

PORT = sys.argv[1] if len(sys.argv) > 1 else 'COM12'
BAUD = 115200
DUR = int(sys.argv[2]) if len(sys.argv) > 2 else 3600
LOG = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'serial_monitor.log')
KEY = re.compile(r'IPP|BJR520|job done|USB device|Error|error|panic|WDT|escF|enter=|vendor|IVEC|Failed|fail|abort|timeout|httpd|heap|assert|Guru|TLSP|TEE')

def main():
    sp = serial.Serial(PORT, BAUD, timeout=0.2)
    sp.dtr = False; sp.rts = False
    with open(LOG, 'a', encoding='utf-8') as f:
        f.write('=== MONITOR START %s port=%s baud=%d ===\n' % (datetime.datetime.now().strftime('%Y-%m-%d %H:%M:%S'), PORT, BAUD))
        f.flush()
        end = time.time() + DUR
        buf = ''
        while time.time() < end:
            try:
                data = sp.read(4096)
            except Exception:
                time.sleep(0.5); continue
            if not data: continue
            buf += data.decode('utf-8', 'replace')
            while '\n' in buf:
                line, buf = buf.split('\n', 1)
                line = line.rstrip('\r').rstrip()
                if not line: continue
                if 'STATUS' in line or KEY.search(line):
                    out = '%s %s' % (datetime.datetime.now().strftime('%H:%M:%S.%f')[:-3], line)
                    try: print(out, flush=True)
                    except Exception: pass
                    f.write(out + '\n'); f.flush()
    sp.close()

if __name__ == '__main__':
    main()
