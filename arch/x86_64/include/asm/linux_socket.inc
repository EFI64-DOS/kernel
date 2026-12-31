// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-or-later
typedef struct { uint16_t family,port; uint32_t ip; uint8_t ip6[16]; uint32_t scope; } LinuxAddress;

static intptr_t linuxSockopt(UserProcess *p,int get,const ArchSyscallFrame *r) {
    unsigned level=r->rsi,name=r->rdx;
    NetRequest q={.value=-1};
    if (level==1 && name==4 && get) q.operation=OS_SOCKERR;
    else if (level==1 && name==6) q.operation=OS_BROADCAST;
    else if (level==1 && name==9) q.operation=OS_KEEPALIVE;
    else if (level==6 && name==1) q.operation=OS_NODELAY;
    else if (!level && name==2) q.operation=OS_TTL;
    else return -92;
    uint32_t len=r->r8;
    if (get) {
        if (!VmmUserRange(p->root,r->r8,4,1)) return -14;
        memcpy(&len,(void *)r->r8,4);
    }
    if (len<4) return -22;
    if (!VmmUserRange(p->root,r->r10,4,get)) return -14;
    if (!get) {
        memcpy(&q.value,(void *)r->r10,4);
        if (q.operation!=OS_TTL) q.value=!!q.value;
        else if (q.value<=0 || q.value>255) return -22;
    }
    int result=FdSocket(p->files,r->rdi,&q,0);
    if (result<0) return linux_error(-result);
    if (get) {
        if (q.operation==OS_SOCKERR && result) result=-linux_error(result);
        memcpy((void *)r->r10,&result,4);
        len=4;
        memcpy((void *)r->r8,&len,4);
    }
    return 0;
}

static intptr_t linuxSocket(UserProcess *p,unsigned nr,const ArchSyscallFrame *r) {
    unsigned fd=r->rdi;
    uintptr_t b=r->rsi,c=r->rdx;
    NetRequest req={0};
    uintptr_t input=0,output=0,len=0;
    int flags=0;
    switch (nr) {
    case 53: {
        unsigned type=b&~0x80800ull;
        if (fd!=1 || (type!=1 && type!=2 && type!=5) || c) return -93;
        if (!VmmUserRange(p->root,r->r10,8,1)) return -14;
        int rc=FdLocalPair(p->files,(int *)r->r10,((b&2048)?O_NONBLOCK:0)|((b&0x80000)?_FNOINHERIT:0),type);
        return rc<0?linux_error(-rc):0;
    }
    case 41:
        req.family=fd;
        if (fd!=1 && fd!=2 && fd!=10) return -97;
        if (b&~0x8080full) return -22;
        flags=b;
        b&=15;
        if (fd==1) {
            if ((b!=1 && b!=2 && b!=5) || c) return -93;
            req.operation=SOCKET_CREATE;
            req.value=b;
            break;
        }
        if ((b!=1 && b!=2) || (c && c!=(b==1?6:17))) return -93;
        req.operation=SOCKET_CREATE;
        req.value=b==2;
        break;
    case 42: case 49:
        input=b; len=c;
        if (!input) return -14;
        req.operation=nr==42?SOCKET_CONNECT:SOCKET_BIND;
        break;
    case 50: req.value=b; req.operation=SOCKET_LISTEN; break;
    case 43: case 288: case 51: case 52:
        output=b; len=c;
        if (nr==288) {
            if (r->r10&~0x80800ull) return -22;
            flags=r->r10;
        }
        req.operation=nr==51?OS_LOCAL:nr==52?OS_PEER:OS_ACCEPT;
        if (!output && req.operation!=OS_ACCEPT) return -14;
        break;
    case 44: case 45:
        if (r->r10&~0x4042ull) return -95;
        if (r->r10&64) flags=2048;
        if (nr==44) {
            input=r->r8;
            req.operation=input?OS_SENDTO:OS_SEND;
        } else {
            output=r->r8;
            req.operation=(r->r10&2)?OS_PEEK:OS_RECV;
        }
        len=r->r9;
        req.buffer=b;
        req.length=c>65535?65535:c;
        if (req.length && !VmmUserRange(p->root,b,req.length,nr==45)) return -14;
        break;
    case 48:
        if (b>2) return -22;
        req.operation=OS_SHUTDOWN; req.value=b+1;
        break;
    default: return -38;
    }
    if (input) {
        LinuxAddress sa={0};
        if (len<2) return -22;
        if (len>110) len=110;
        if (!VmmUserRange(p->root,input,len,0)) return -14;
        memcpy(&sa,(void *)input,len>sizeof sa?sizeof sa:len);
        req.family=sa.family;
        if (sa.family==1) {
            req.nameLen=len-2;
            memcpy(req.name,(void *)(input+2),req.nameLen);
            if (req.name[0]) {
                unsigned i=0;
                while (i<req.nameLen && req.name[i]) i++;
                if (i<108) req.nameLen=i+1;
            }
        } else {
        if (sa.family!=2 && sa.family!=10) return -97;
        if (len<(sa.family==10?28:16)) return -22;
        memcpy(req.ip6,sa.ip6,16);
        req.scope=sa.scope;
        req.address=__builtin_bswap32(sa.ip);
        req.port=__builtin_bswap16(sa.port);
        }
    }
    uint32_t size=0;
    if (output) {
        if (!VmmUserRange(p->root,len,4,1)) return -14;
        memcpy(&size,(void *)len,4);
        if (size>110) size=110;
        if (size && !VmmUserRange(p->root,output,size,1)) return -14;
    }
    int opts=((flags&2048)?O_NONBLOCK:0)|((flags&0x80000)?_FNOINHERIT:0);
    p->inside=SYS_INET+1;
    p->waiting=1;
    int rc=FdSocket(p->files,fd,&req,opts);
    p->waiting=p->inside=0;
    if (rc<0) return linux_error(-rc);
    if (output) {
        if (req.operation==OS_ACCEPT) {
            req.operation=OS_PEER;
            int err=FdSocket(p->files,rc,&req,0);
            if (err<0) {
                native_call(p,SYS_CLOSE,rc,0,0);
                return linux_error(-err);
            }
        }
        LinuxAddress sa={req.family,__builtin_bswap16(req.port),__builtin_bswap32(req.address),{0}};
        if (req.family==10) {
            memcpy(sa.ip6,req.ip6,16);
            sa.scope=req.scope;
        }
        unsigned actual=req.family==10?28:16;
        if (req.family==1) {
            uint8_t addr[110]={1};
            actual=2+req.nameLen;
            memcpy(addr+2,req.name,req.nameLen);
            memcpy((void *)output,addr,size<actual?size:actual);
        } else memcpy((void *)output,&sa,size<actual?size:actual);
        size=actual;
        memcpy((void *)len,&size,4);
    }
    return rc;
}
