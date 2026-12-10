#!/usr/bin/env python3
"""Bounded userspace transport for Quectel EC200U's dedicated USB AT interface."""
import ctypes as C, os, re, sys, time
library = os.environ.get("ELDER_LIBUSB")
if not library:
    raise OSError("未配置 ELDER_LIBUSB")
l=C.CDLL(library)
VP=C.c_void_p
I=C.c_int
B=C.c_uint8
W=C.c_uint16
U=C.c_uint
P=C.POINTER
def binding(name, result, *args):
    f=getattr(l,"libusb_"+name)
    f.restype, f.argtypes=result,args
    return f
init=binding("init",I,P(VP))
exit_usb=binding("exit",None,VP)
open_dev=binding("open_device_with_vid_pid",VP,VP,W,W)
close=binding("close",None,VP)
claim=binding("claim_interface",I,VP,I)
release=binding("release_interface",I,VP,I)
ctl=binding("control_transfer",I,VP,B,B,W,W,P(B),W,U)
bulk=binding("bulk_transfer",I,VP,B,P(B),I,P(I),U)
errname=binding("error_name",C.c_char_p,I)
def checked(status):
    if status<0:
        raise OSError(errname(status).decode())
    return status
def is_allowed(command):
    return command in ("AT", "AT+QTTS=?", "AT+CSQ", "AT+QNWINFO", "AT+CIREG?") or bool(
        re.fullmatch(r'AT\+QTTS=1,"(?:[0-9A-F]{4}){1,120}"', command)
    )
def transact(command):
    if not is_allowed(command):
        raise ValueError("Unsupported test command")
    ctx=VP()
    checked(init(C.byref(ctx)))
    try:
        dev=open_dev(ctx,0x2c7c,0x0901)
        if not dev:
            raise OSError("Cannot open Quectel USB 2c7c:0901")
        try:
            d=(B*4096)()
            # Standard USB GET_DESCRIPTOR (configuration).
            n=checked(ctl(dev,0x80,6,0x0200,0,d,len(d),500))
            eps={}
            on_interface=False
            i=0
            while i+2<=n and d[i]>=2 and i+d[i]<=n:
                kind=d[i+1]
                if kind==4 and d[i]>=9:
                    on_interface=d[i+2]==2 and d[i+3]==0 and d[i+5]==255
                elif on_interface and kind==5 and d[i]>=7 and (d[i+3]&3)==2:
                    ep=d[i+2]
                    eps[bool(ep & 128)]=ep
                i+=d[i]
            if len(eps)!=2:
                raise OSError("Dedicated USB AT interface 2 not found")
            checked(claim(dev,2))
            try:
                # Across USB opens the modem can queue an earlier response or URC.
                # Drain only this IN endpoint; do not alter URC route or configuration.
                packet=(B*512)()
                got=I()
                for _ in range(8):
                    got.value=0
                    rc=bulk(dev,eps[True],packet,len(packet),C.byref(got),50)
                    if rc==-7:
                        break
                    checked(rc)
                else:
                    raise OSError("AT 接口有持续数据，未发送命令")
                wire=command.encode("ascii")+b"\r\n"
                buf=(B*len(wire)).from_buffer_copy(wire)
                got=I()
                checked(bulk(dev,eps[False],buf,len(buf),C.byref(got),500))
                if got.value!=len(wire):
                    raise OSError("Incomplete AT command")
                chunks=bytearray()
                prefix = {
                    "AT+QTTS=?": b"+QTTS:",
                    "AT+CSQ": b"+CSQ:",
                    "AT+QNWINFO": b"+QNWINFO:",
                    "AT+CIREG?": b"+CIREG:",
                }.get(command)
                end=time.monotonic()+1.8
                while time.monotonic()<end:
                    got=I()
                    rc=bulk(dev,eps[True],packet,len(packet),C.byref(got),250)
                    if got.value:
                        chunks.extend(packet[:got.value])
                        for terminal in re.finditer(
                            rb"(?:^|[\r\n])(OK|ERROR|\+CME ERROR:[^\r\n]*)(?=[\r\n])", chunks
                        ):
                            body=chunks[:terminal.start()]
                            if terminal[1]!=b"OK" or prefix is None or prefix in body:
                                return bytes(chunks)
                        if len(chunks)>8192:
                            raise OSError("AT 响应超过上限")
                    if rc!=-7:
                        checked(rc)
                raise OSError("AT 指令等待超时（未收到完整应答）")
            finally:
                release(dev,2)
        finally:
            close(dev)
    finally:
        exit_usb(ctx)
if __name__=="__main__":
    for command in sys.argv[1:]:
        a=transact(command)
        print(command, a.decode("ascii",errors="replace").strip())
        if not a: sys.exit(2)
