import struct, sys

def u32(b, o): return struct.unpack_from('<I', b, o)[0]
def u64(b, o): return struct.unpack_from('<Q', b, o)[0]
def i32(b, o): return struct.unpack_from('<i', b, o)[0]
def cstr(b, o, n):
    s = b[o:o+n].split(b'\x00', 1)[0]
    return s.decode('utf-8', 'replace')

def align16(x): return (x + 15) & ~15

W = {
    0x1:'STR_DESC',0x2:'U32_DESC',0x3:'U64_DESC',0x4:'I32_DESC',0x5:'I64_DESC',0x6:'BIN_DESC',
    0x11:'ARRAY',0x12:'TYPEDEF',0x13:'CONT_BEGIN',0x14:'CONT_END',
    0x30:'LIB_LOADINFO',0x31:'LIB_LOADINFO64',0x36:'PID',0x37:'PROCNAME',0x38:'NESTED',
    0x901:'IOSTATS',0x902:'MEMIO',0x903:'CONT_TASK',0x904:'CONT_THREAD',
    0x905:'TASK_SNAPSHOT',0x906:'THREAD_SNAPSHOT',0x909:'THREAD_NAME',
    0x90a:'KERN_FRAME32',0x90b:'KERN_FRAME64',0x90c:'USER_FRAME32',0x90d:'USER_FRAME64',
    0x913:'KERN_LR',0x914:'KERN_LR64',0x915:'USER_LR',0x916:'USER_LR64',
    0x91d:'WAITINFO',0x929:'TURNSTILE',
    0xf19158ed:'BUFFER_END',
}

WAITTYPE = {
    0:'None',1:'KernelMutex',2:'PortReceive',3:'PortSend',4:'Semaphore',
    5:'PThreadMutex',6:'PThreadRWLockRead',7:'PThreadRWLockWrite',
    8:'PThreadCondVar',9:'PThreadJoin',10:'Workqueue',11:'Workloop',
    12:'ThreadCall',13:'Futex',14:'FutexPrivate',15:'WaitQueue',
    16:'UserLock',17:'UPL',18:'PhysFootprint',19:'Exclaves',
}

def parse(path, debug=False):
    with open(path, 'rb') as f:
        b = f.read()
    if len(b) < 16:
        raise SystemExit("%s: too short to be a stackshot" % path)
    print("file=%s size=%d magic=%#x" % (path, len(b), u32(b, 0)))
    off = 16
    items = 0
    cur_pid = None; cur_comm = None; cur_tid = None
    tasks = {}
    debug_items = []
    while off + 16 <= len(b):
        t = u32(b, off); sz = u32(b, off+4); fl = u64(b, off+8)
        if len(debug_items) < 40:
            debug_items.append((off, t, sz, fl))
        if t == 0xf19158ed:
            break
        if sz > len(b) - off - 16:
            sz = len(b) - off - 16
        data = b[off+16:off+16+sz]
        real = sz - (fl & 0xf) if (fl & 0x80) else sz
        if real < 0:
            real = 0
        if 0x20 <= t <= 0x2f:
            etype = (fl >> 32) & 0xffffffff
            count = fl & 0xffffffff
            esz = (sz // count) if count else 0
            if etype in (0x90a,0x90b,0x90c,0x90d,0x913,0x914,0x915,0x916) and \
               cur_pid is not None and cur_tid is not None and cur_pid in tasks:
                frames = []
                for i in range(count):
                    o = i*esz
                    if etype in (0x90b,0x90d) and o+16 <= len(data):
                        frames.append(u64(data,o))
                    elif etype in (0x90a,0x90c) and o+8 <= len(data):
                        frames.append(u32(data,o))
                    elif etype in (0x914,0x916) and o+8 <= len(data):
                        frames.append(u64(data,o))
                    elif etype in (0x913,0x915) and o+4 <= len(data):
                        frames.append(u32(data,o))
                kind = 'kern' if etype in (0x90a,0x90b,0x913,0x914) else 'user'
                tasks[cur_pid].setdefault(kind,{})[cur_tid] = frames
        else:
            if t == 0x905 and real >= 120:
                cur_pid = i32(data, 84)
                cur_comm = cstr(data, 88, 32)
                tasks.setdefault(cur_pid, {'comm':cur_comm,'names':{},'kern':{},'user':{},'wait':{}})
                tasks[cur_pid]['comm'] = cur_comm
            elif t == 0x906 and real >= 8:
                cur_tid = u64(data, 0)
            elif t == 0x909 and cur_pid is not None and cur_tid is not None and cur_pid in tasks:
                tasks[cur_pid]['names'][cur_tid] = cstr(data, 0, real)
            elif t == 0x91d and cur_pid is not None and cur_tid is not None and cur_pid in tasks and real >= 24:
                owner=u64(data,0); waiter=u64(data,8); ctx=u64(data,16)
                wt=data[24] if real > 24 else 0
                tasks[cur_pid]['wait'][cur_tid] = (owner,waiter,ctx,wt)
        off = align16(off+16+sz)
        items += 1
    if debug:
        print("first items:")
        for it in debug_items:
            print("  off=%#x type=%#x(%s) size=%d flags=%#x" % (it[0], it[1], W.get(it[1],'?'), it[2], it[3]))
    print("items=%d tasks=%d" % (items, len(tasks)))
    return tasks

if __name__ == '__main__':
    args = [a for a in sys.argv[1:] if a != '-d']
    if not args:
        sys.exit("usage: parse_stackshot.py [-d] FILE [COMM ...]")
    dbg = '-d' in sys.argv[1:]
    path = args[0]
    tasks = parse(path, debug=dbg)
    want = args[1:]
    for pid, info in sorted(tasks.items(), key=lambda kv: (kv[0] is None, kv[0])):
        comm = info.get('comm','')
        if want:
            if not any(w.lower() in comm.lower() for w in want) and str(pid) not in want:
                continue
        print("=== pid %s %s ===" % (pid, comm))
        for tid, frames in info.get('kern',{}).items():
            nm = info.get('names',{}).get(tid,'')
            wi = info.get('wait',{}).get(tid)
            ws = ''
            if wi:
                ws = ' wait=%s(owner=%#x ctx=%#x)' % (WAITTYPE.get(wi[3], wi[3]), wi[0], wi[2])
            print("  th %d %-24s%s" % (tid, nm, ws))
            print("    kern: " + " ".join(hex(x) for x in frames[:30]))
        for tid, frames in info.get('user',{}).items():
            nm = info.get('names',{}).get(tid,'')
            print("  th %d %-24s user: %s" % (tid, nm, " ".join(hex(x) for x in frames[:15])))