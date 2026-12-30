import socket,sys,time
host,port,cmd,wait=sys.argv[1],int(sys.argv[2]),sys.argv[3],float(sys.argv[4])
s=socket.create_connection((host,port),timeout=5)
time.sleep(1); s.settimeout(1)
def rd():
    out=b''
    try:
        while True:
            d=s.recv(65536)
            if not d:break
            out+=d
    except Exception: pass
    return out
rd(); s.sendall((cmd+'\n').encode()); t=time.time(); out=b''
while time.time()-t<wait: out+=rd()
print(out.decode(errors='replace'))
