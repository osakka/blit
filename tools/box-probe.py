#!/usr/bin/python3 -I
"""What run-gates-boxed.sh needs of the box it is started in, asked in two
seconds: `NO` before a line is something missing. Run it as the box's root,
the same way. The waiting time may be missing: the gates then judge wall time
(ADR 0250), and a busy host can fail them."""
import os,socket,ctypes,fcntl,pty,select,struct,tempfile,resource
def t(n,f):
    try: r=f(); print('ok  ' if r is not False else 'NO  ',n,'' if r in (None,True,False) else r)
    except Exception as e: print('NO  ',n,type(e).__name__,e)
def seal():
    fd=os.memfd_create('x',os.MFD_ALLOW_SEALING); os.write(fd,b'a'); fcntl.fcntl(fd,1033,2|4|8); return fcntl.fcntl(fd,1034)&14==14
def seq():
    a=socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET); a.bind('\0blit-probe-%d'%os.getpid()); a.listen(1); b=socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET); b.connect(a.getsockname()); c,_=a.accept(); r=struct.unpack('iII',b.getsockopt(socket.SOL_SOCKET,socket.SO_PEERCRED,12)); return r[1]==os.getuid()
def fds():
    a,b=socket.socketpair(); socket.send_fds(a,[b'x'],[0]); return len(socket.recv_fds(b,1,1)[1])==1
def ino():
    l=ctypes.CDLL(None); d=tempfile.mkdtemp(); f=l.inotify_init1(0o4000); assert f>=0 and l.inotify_add_watch(f,d.encode(),0x100)>=0; open(d+'/a','w').close(); return bool(select.select([f],[],[],1)[0])
def tcp():
    s=socket.socket(); s.bind(('127.0.0.1',0)); s.listen(1); socket.create_connection(s.getsockname(),2); return True
def ex():
    p=tempfile.mktemp(dir='/tmp'); open(p,'w').write('#!/bin/sh\nexit 0\n'); os.chmod(p,0o755); return os.system(p)==0
t('waiting time /proc/thread-self/schedstat',lambda:open('/proc/thread-self/schedstat').read().strip())
t('sealed memfd',seal); t('abstract seqpacket + peer uid',seq); t('descriptors over a socket',fds); t('inotify',ino); t('loopback',tcp); t('pty',lambda: pty.openpty() and True); t('/tmp executes',ex)
t('timerfd',lambda: ctypes.CDLL(None).timerfd_create(1,0)>=0); t('/ is root\'s',lambda: os.stat('/').st_uid==0); t('/tmp owner',lambda:'uid %d'%os.stat('/tmp').st_uid)
t('/dev',lambda:' '.join(d for d in ('null','zero','urandom','ptmx','pts','tty','fd','stdin','stdout','stderr','shm') if not os.path.lexists('/dev/'+d)) or True)
t('kernel in /boot readable',lambda: any(os.access('/boot/'+f,os.R_OK) for f in os.listdir('/boot') if f.startswith('vmlinuz')))
for c in ('setpriv','mount','ss','pgrep','Xwayland','qemu-system-x86_64','hibr','groff','ruby','tcc','gcc','cpio','xz','busybox','systemctl','dbus-daemon'): t(c,lambda: any(os.access(p+'/'+c,1) for p in os.environ['PATH'].split(':')))
t('open files',lambda:'%d %d'%resource.getrlimit(resource.RLIMIT_NOFILE)); t('processes',lambda:'%d %d'%resource.getrlimit(resource.RLIMIT_NPROC))
