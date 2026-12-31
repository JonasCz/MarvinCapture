import sys
def atn(h):
    b=bytes.fromhex(h[:6]); v=b[0]|b[1]<<8|b[2]<<16; return v>>1,v&1
def tc(h,fps=25):
    if h[:8]=='ffffffff' or len(h)<8: return None
    b=bytes.fromhex(h[:8]); d=lambda x,m:(x&15)+10*((x&m)>>4)
    return d(b[3],0x30)*3600+d(b[2],0x70)*60+d(b[1],0x70)+d(b[0],0x30)/fps
