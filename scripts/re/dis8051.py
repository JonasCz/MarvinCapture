#!/usr/bin/env python3
"""Small recursive-descent 8051 disassembler with FX2 register names.
Usage: python3 -I dis8051.py image.bin [entry_hex ...] > listing.txt
Static analysis only; never executes the image."""
import sys

SFR = {0x80:'IOA',0x81:'SP',0x82:'DPL',0x83:'DPH',0x84:'DPL1',0x85:'DPH1',0x86:'DPS',0x87:'PCON',
 0x88:'TCON',0x89:'TMOD',0x8A:'TL0',0x8B:'TL1',0x8C:'TH0',0x8D:'TH1',0x8E:'CKCON',0x90:'IOB',
 0x91:'EXIF',0x92:'MPAGE',0x98:'SCON0',0x99:'SBUF0',0x9A:'AUTOPTRH1',0x9B:'AUTOPTRL1',0x9D:'AUTOPTRH2',
 0x9E:'AUTOPTRL2',0xA0:'IOC',0xA1:'INT2CLR',0xA2:'INT4CLR',0xA8:'IE',0xAA:'EP2468STAT',0xAB:'EP24FIFOFLGS',
 0xAC:'EP68FIFOFLGS',0xAF:'AUTOPTRSETUP',0xB0:'IOD',0xB1:'IOE',0xB2:'OEA',0xB3:'OEB',0xB4:'OEC',0xB5:'OED',
 0xB6:'OEE',0xB8:'IP',0xBA:'EP01STAT',0xBB:'GPIFTRIG',0xBD:'GPIFSGLDATH',0xBE:'GPIFSGLDATLX',0xBF:'GPIFSGLDATLNOX',
 0xC0:'SCON1',0xC1:'SBUF1',0xC8:'T2CON',0xCA:'RCAP2L',0xCB:'RCAP2H',0xCC:'TL2',0xCD:'TH2',0xD0:'PSW',
 0xD8:'EICON',0xE0:'ACC',0xE8:'EIE',0xF0:'B',0xF8:'EIP'}
BITSFR = {0x80:'IOA',0x88:'TCON',0x90:'IOB',0x98:'SCON0',0xA0:'IOC',0xA8:'IE',0xB0:'IOD',0xB8:'IP',
 0xC0:'SCON1',0xC8:'T2CON',0xD0:'PSW',0xD8:'EICON',0xE0:'ACC',0xE8:'EIE',0xF0:'B',0xF8:'EIP'}
BITNAMES = {0x88+i:n for i,n in enumerate(['IT0','IE0','IT1','IE1','TR0','TF0','TR1','TF1'])}
BITNAMES.update({0xA8+i:n for i,n in enumerate(['EX0','ET0','EX1','ET1','ES0','ET2','ES1','EA'])})
BITNAMES.update({0xD0+i:n for i,n in enumerate(['P','F1','OV','RS0','RS1','F0','AC','CY'])})
BITNAMES.update({0xE8+i:n for i,n in enumerate(['EUSB','EI2C','EIEX4','EIEX5','EIEX6','b5','b6','b7'])})
BITNAMES.update({0xD8+i:n for i,n in enumerate(['b0','b1','b2','INT6','RESI','ERESI','b6','SMOD1'])})
for base,p in ((0x80,'PA'),(0xB0,'PD')):
    for i in range(8): BITNAMES[base+i]=f'{p}{i}'
for i in range(8): BITNAMES[0x90+i]=f'PB{i}'; BITNAMES[0xA0+i]=f'PC{i}'

XREG = {0xE600:'CPUCS',0xE601:'IFCONFIG',0xE602:'PINFLAGSAB',0xE603:'PINFLAGSCD',0xE604:'FIFORESET',
 0xE605:'BREAKPT',0xE606:'BPADDRH',0xE607:'BPADDRL',0xE608:'UART230',0xE609:'FIFOPINPOLAR',0xE60A:'REVID',
 0xE60B:'REVCTL',0xE60C:'GPIFHOLDAMOUNT',0xE610:'EP1OUTCFG',0xE611:'EP1INCFG',0xE612:'EP2CFG',0xE613:'EP4CFG',
 0xE614:'EP6CFG',0xE615:'EP8CFG',0xE618:'EP2FIFOCFG',0xE619:'EP4FIFOCFG',0xE61A:'EP6FIFOCFG',0xE61B:'EP8FIFOCFG',
 0xE620:'EP2AUTOINLENH',0xE621:'EP2AUTOINLENL',0xE622:'EP4AUTOINLENH',0xE623:'EP4AUTOINLENL',0xE624:'EP6AUTOINLENH',
 0xE625:'EP6AUTOINLENL',0xE626:'EP8AUTOINLENH',0xE627:'EP8AUTOINLENL',0xE628:'ECCCFG',0xE629:'ECCRESET',
 0xE630:'EP2FIFOPFH',0xE631:'EP2FIFOPFL',0xE632:'EP4FIFOPFH',0xE633:'EP4FIFOPFL',0xE634:'EP6FIFOPFH',0xE635:'EP6FIFOPFL',
 0xE636:'EP8FIFOPFH',0xE637:'EP8FIFOPFL',0xE640:'EP2ISOINPKTS',0xE641:'EP4ISOINPKTS',0xE642:'EP6ISOINPKTS',
 0xE643:'EP8ISOINPKTS',0xE648:'INPKTEND',0xE649:'OUTPKTEND',0xE650:'EP2FIFOIE',0xE651:'EP2FIFOIRQ',
 0xE652:'EP4FIFOIE',0xE653:'EP4FIFOIRQ',0xE654:'EP6FIFOIE',0xE655:'EP6FIFOIRQ',0xE656:'EP8FIFOIE',0xE657:'EP8FIFOIRQ',
 0xE658:'IBNIE',0xE659:'IBNIRQ',0xE65A:'NAKIE',0xE65B:'NAKIRQ',0xE65C:'USBIE',0xE65D:'USBIRQ',0xE65E:'EPIE',
 0xE65F:'EPIRQ',0xE660:'GPIFIE',0xE661:'GPIFIRQ',0xE662:'USBERRIE',0xE663:'USBERRIRQ',0xE664:'ERRCNTLIM',
 0xE665:'CLRERRCNT',0xE666:'INT2IVEC',0xE667:'INT4IVEC',0xE668:'INTSETUP',0xE670:'PORTACFG',0xE671:'PORTCCFG',
 0xE672:'PORTECFG',0xE678:'I2CS',0xE679:'I2DAT',0xE67A:'I2CTL',0xE67B:'XAUTODAT1',0xE67C:'XAUTODAT2',
 0xE67D:'UDMACRCH',0xE67E:'UDMACRCL',0xE67F:'UDMACRCQUAL',0xE680:'USBCS',0xE681:'SUSPEND',0xE682:'WAKEUPCS',
 0xE683:'TOGCTL',0xE684:'USBFRAMEH',0xE685:'USBFRAMEL',0xE686:'MICROFRAME',0xE687:'FNADDR',0xE68A:'EP0BCH',
 0xE68B:'EP0BCL',0xE68D:'EP1OUTBC',0xE68F:'EP1INBC',0xE690:'EP2BCH',0xE691:'EP2BCL',0xE694:'EP4BCH',0xE695:'EP4BCL',
 0xE698:'EP6BCH',0xE699:'EP6BCL',0xE69C:'EP8BCH',0xE69D:'EP8BCL',0xE6A0:'EP0CS',0xE6A1:'EP1OUTCS',0xE6A2:'EP1INCS',
 0xE6A3:'EP2CS',0xE6A4:'EP4CS',0xE6A5:'EP6CS',0xE6A6:'EP8CS',0xE6A7:'EP2FIFOFLGS',0xE6A8:'EP4FIFOFLGS',
 0xE6A9:'EP6FIFOFLGS',0xE6AA:'EP8FIFOFLGS',0xE6AB:'EP2FIFOBCH',0xE6AC:'EP2FIFOBCL',0xE6AD:'EP4FIFOBCH',
 0xE6AE:'EP4FIFOBCL',0xE6AF:'EP6FIFOBCH',0xE6B0:'EP6FIFOBCL',0xE6B1:'EP8FIFOBCH',0xE6B2:'EP8FIFOBCL',
 0xE6B3:'SUDPTRH',0xE6B4:'SUDPTRL',0xE6B5:'SUDPTRCTL',0xE6B8:'SETUPDAT0(bmRequestType)',0xE6B9:'SETUPDAT1(bRequest)',
 0xE6BA:'SETUPDAT2(wValueL)',0xE6BB:'SETUPDAT3(wValueH)',0xE6BC:'SETUPDAT4(wIndexL)',0xE6BD:'SETUPDAT5(wIndexH)',
 0xE6BE:'SETUPDAT6(wLengthL)',0xE6BF:'SETUPDAT7(wLengthH)',0xE6C0:'GPIFWFSELECT',0xE6C1:'GPIFIDLECS',
 0xE6C2:'GPIFIDLECTL',0xE6C3:'GPIFCTLCFG',0xE6C4:'GPIFADRH',0xE6C5:'GPIFADRL',0xE6CE:'GPIFTCB3',0xE6CF:'GPIFTCB2',
 0xE6D0:'GPIFTCB1',0xE6D1:'GPIFTCB0',0xE6D2:'EP2GPIFFLGSEL',0xE6D3:'EP2GPIFPFSTOP',0xE6D4:'EP2GPIFTRIG',
 0xE6DA:'EP4GPIFFLGSEL',0xE6DB:'EP4GPIFPFSTOP',0xE6DC:'EP4GPIFTRIG',0xE6E2:'EP6GPIFFLGSEL',0xE6E3:'EP6GPIFPFSTOP',
 0xE6E4:'EP6GPIFTRIG',0xE6EA:'EP8GPIFFLGSEL',0xE6EB:'EP8GPIFPFSTOP',0xE6EC:'EP8GPIFTRIG',0xE6F0:'XGPIFSGLDATH',
 0xE6F1:'XGPIFSGLDATLX',0xE6F2:'XGPIFSGLDATLNOX',0xE6F3:'GPIFREADYCFG',0xE6F4:'GPIFREADYSTAT',0xE6F5:'GPIFABORT',
 0xE740:'EP0BUF',0xE780:'EP1OUTBUF',0xE7C0:'EP1INBUF',0xF000:'EP2FIFOBUF',0xF400:'EP4FIFOBUF',0xF800:'EP6FIFOBUF',
 0xFC00:'EP8FIFOBUF'}
for i in range(0x40): XREG.setdefault(0xE740+i, f'EP0BUF+{i:#x}'); XREG.setdefault(0xE780+i, f'EP1OUTBUF+{i:#x}'); XREG.setdefault(0xE7C0+i, f'EP1INBUF+{i:#x}')
for i in range(0x80): XREG.setdefault(0xE400+i, f'GPIF_WAVE_DATA+{i:#x}')

def dname(a):
    if a < 0x80: return f'{a:#04x}'
    return SFR.get(a, f'SFR_{a:02X}')
def bname(b):
    if b in BITNAMES: return BITNAMES[b]
    if b < 0x80: return f'{0x20 + b//8:#04x}.{b%8}'
    base = b & 0xF8
    return f'{BITSFR.get(base, hex(base))}.{b&7}'

# (mnemonic template, length) ; operand kinds: d=direct, i=imm8, b=bit, r=rel, a11, a16, I=imm16
OPS = {}
def op(code, length, fmt): OPS[code] = (length, fmt)
op(0x00,1,'NOP'); op(0x02,3,'LJMP {a16}'); op(0x03,1,'RR A'); op(0x04,1,'INC A'); op(0x05,2,'INC {d1}')
op(0x06,1,'INC @R0'); op(0x07,1,'INC @R1')
op(0x10,3,'JBC {b1},{r3}'); op(0x12,3,'LCALL {a16}'); op(0x13,1,'RRC A'); op(0x14,1,'DEC A'); op(0x15,2,'DEC {d1}')
op(0x16,1,'DEC @R0'); op(0x17,1,'DEC @R1'); op(0x20,3,'JB {b1},{r3}'); op(0x22,1,'RET'); op(0x23,1,'RL A')
op(0x24,2,'ADD A,#{i1}'); op(0x25,2,'ADD A,{d1}'); op(0x26,1,'ADD A,@R0'); op(0x27,1,'ADD A,@R1')
op(0x30,3,'JNB {b1},{r3}'); op(0x32,1,'RETI'); op(0x33,1,'RLC A'); op(0x34,2,'ADDC A,#{i1}'); op(0x35,2,'ADDC A,{d1}')
op(0x36,1,'ADDC A,@R0'); op(0x37,1,'ADDC A,@R1'); op(0x40,2,'JC {r2}'); op(0x42,2,'ORL {d1},A'); op(0x43,3,'ORL {d1},#{i2}')
op(0x44,2,'ORL A,#{i1}'); op(0x45,2,'ORL A,{d1}'); op(0x46,1,'ORL A,@R0'); op(0x47,1,'ORL A,@R1')
op(0x50,2,'JNC {r2}'); op(0x52,2,'ANL {d1},A'); op(0x53,3,'ANL {d1},#{i2}'); op(0x54,2,'ANL A,#{i1}'); op(0x55,2,'ANL A,{d1}')
op(0x56,1,'ANL A,@R0'); op(0x57,1,'ANL A,@R1'); op(0x60,2,'JZ {r2}'); op(0x62,2,'XRL {d1},A'); op(0x63,3,'XRL {d1},#{i2}')
op(0x64,2,'XRL A,#{i1}'); op(0x65,2,'XRL A,{d1}'); op(0x66,1,'XRL A,@R0'); op(0x67,1,'XRL A,@R1')
op(0x70,2,'JNZ {r2}'); op(0x72,2,'ORL C,{b1}'); op(0x73,1,'JMP @A+DPTR'); op(0x74,2,'MOV A,#{i1}'); op(0x75,3,'MOV {d1},#{i2}')
op(0x76,2,'MOV @R0,#{i1}'); op(0x77,2,'MOV @R1,#{i1}'); op(0x80,2,'SJMP {r2}'); op(0x82,2,'ANL C,{b1}'); op(0x83,1,'MOVC A,@A+PC')
op(0x84,1,'DIV AB'); op(0x85,3,'MOV {d2},{d1}'); op(0x86,2,'MOV {d1},@R0'); op(0x87,2,'MOV {d1},@R1')
op(0x90,3,'MOV DPTR,#{I}'); op(0x92,2,'MOV {b1},C'); op(0x93,1,'MOVC A,@A+DPTR'); op(0x94,2,'SUBB A,#{i1}'); op(0x95,2,'SUBB A,{d1}')
op(0x96,1,'SUBB A,@R0'); op(0x97,1,'SUBB A,@R1'); op(0xA0,2,'ORL C,/{b1}'); op(0xA2,2,'MOV C,{b1}'); op(0xA3,1,'INC DPTR')
op(0xA4,1,'MUL AB'); op(0xA5,1,'DB 0A5h'); op(0xA6,2,'MOV @R0,{d1}'); op(0xA7,2,'MOV @R1,{d1}'); op(0xB0,2,'ANL C,/{b1}')
op(0xB2,2,'CPL {b1}'); op(0xB3,1,'CPL C'); op(0xB4,3,'CJNE A,#{i1},{r3}'); op(0xB5,3,'CJNE A,{d1},{r3}')
op(0xB6,3,'CJNE @R0,#{i1},{r3}'); op(0xB7,3,'CJNE @R1,#{i1},{r3}'); op(0xC0,2,'PUSH {d1}'); op(0xC2,2,'CLR {b1}'); op(0xC3,1,'CLR C')
op(0xC4,1,'SWAP A'); op(0xC5,2,'XCH A,{d1}'); op(0xC6,1,'XCH A,@R0'); op(0xC7,1,'XCH A,@R1'); op(0xD0,2,'POP {d1}')
op(0xD2,2,'SETB {b1}'); op(0xD3,1,'SETB C'); op(0xD4,1,'DA A'); op(0xD5,3,'DJNZ {d1},{r3}'); op(0xD6,1,'XCHD A,@R0'); op(0xD7,1,'XCHD A,@R1')
op(0xE0,1,'MOVX A,@DPTR'); op(0xE2,1,'MOVX A,@R0'); op(0xE3,1,'MOVX A,@R1'); op(0xE4,1,'CLR A'); op(0xE5,2,'MOV A,{d1}')
op(0xE6,1,'MOV A,@R0'); op(0xE7,1,'MOV A,@R1'); op(0xF0,1,'MOVX @DPTR,A'); op(0xF2,1,'MOVX @R0,A'); op(0xF3,1,'MOVX @R1,A')
op(0xF4,1,'CPL A'); op(0xF5,2,'MOV {d1},A'); op(0xF6,1,'MOV @R0,A'); op(0xF7,1,'MOV @R1,A')
for n in range(8):
    op(0x08+n,1,f'INC R{n}'); op(0x18+n,1,f'DEC R{n}'); op(0x28+n,1,f'ADD A,R{n}'); op(0x38+n,1,f'ADDC A,R{n}')
    op(0x48+n,1,f'ORL A,R{n}'); op(0x58+n,1,f'ANL A,R{n}'); op(0x68+n,1,f'XRL A,R{n}'); op(0x78+n,2,f'MOV R{n},#{{i1}}')
    op(0x88+n,2,f'MOV {{d1}},R{n}'); op(0x98+n,1,f'SUBB A,R{n}'); op(0xA8+n,2,f'MOV R{n},{{d1}}'); op(0xB8+n,3,f'CJNE R{n},#{{i1}},{{r3}}')
    op(0xC8+n,1,f'XCH A,R{n}'); op(0xD8+n,2,f'DJNZ R{n},{{r2}}'); op(0xE8+n,1,f'MOV A,R{n}'); op(0xF8+n,1,f'MOV R{n},A')
for k in range(8):
    op(0x01+k*0x20,2,'AJMP {a11}'); op(0x11+k*0x20,2,'ACALL {a11}')
op(0xA5,1,'DB A5')

def decode(img, pc):
    c = img[pc]
    if c not in OPS: return 1, f'DB {c:#04x}', [], None
    ln, fmt = OPS[c]
    b = img[pc:pc+ln]
    if len(b) < ln: return 1, f'DB {c:#04x}', [], None
    f = {}
    targets = []
    if ln > 1: f['d1'] = dname(b[1]); f['i1'] = f'{b[1]:#04x}'; f['b1'] = bname(b[1])
    if ln > 2: f['i2'] = f'{b[2]:#04x}'; f['d2'] = dname(b[2])
    if '{r2}' in fmt: t = (pc+2+((b[1]^0x80)-0x80)) & 0xFFFF; f['r2'] = f'L{t:04X}'; targets.append(t)
    if '{r3}' in fmt: t = (pc+3+((b[2]^0x80)-0x80)) & 0xFFFF; f['r3'] = f'L{t:04X}'; targets.append(t)
    if '{a16}' in fmt: t = (b[1]<<8)|b[2]; f['a16'] = f'L{t:04X}'; targets.append(t)
    if '{a11}' in fmt: t = ((pc+2)&0xF800)|((c>>5)<<8)|b[1]; f['a11'] = f'L{t:04X}'; targets.append(t)
    if '{I}' in fmt:
        v=(b[1]<<8)|b[2]; f['I'] = f'{v:#06x}' + (f' ({XREG[v]})' if v in XREG else '')
    if c == 0x85: f['d1'] = dname(b[1]); f['d2'] = dname(b[2])  # MOV dst(b2),src(b1)
    return ln, fmt.format(**f), targets, c

def analyse(img, entries):
    seen = {}
    work = list(entries)
    calls = set(); jtabs=[]
    while work:
        pc = work.pop()
        while 0 <= pc < len(img) and pc not in seen:
            ln, txt, tg, c = decode(img, pc)
            seen[pc] = (ln, txt)
            if c is None: break
            for t in tg:
                if t not in seen: work.append(t)
            if c in (0x12,) or (c & 0x1F) == 0x11: calls.update(tg)
            if c == 0x73:
                # jump table of AJMP/LJMP right after JMP @A+DPTR (DPTR loaded with pc+1)
                q = pc + 1
                while q < len(img) and ((img[q] & 0x1F) == 0x01 or img[q] == 0x02):
                    l2, _, tg2, _ = decode(img, q)
                    seen[q] = (l2, decode(img, q)[1] + '   ; jump-table entry')
                    for t in tg2:
                        if t not in seen: work.append(t)
                    q += l2
            if c in (0x22, 0x32, 0x02, 0x80, 0x73) or (c & 0x1F) == 0x01: break
            pc += ln
    return seen, calls

if __name__ == '__main__':
    img = open(sys.argv[1], 'rb').read()
    entries = [int(x, 16) for x in sys.argv[2:]] or [0]
    seen, calls = analyse(img, entries)
    pc = 0
    while pc < len(img):
        if pc in seen:
            ln, txt = seen[pc]
            hx = ' '.join(f'{x:02x}' for x in img[pc:pc+ln])
            lab = ('\n; ---- sub_%04X ----\n' % pc) if pc in calls else ''
            print(f'{lab}L{pc:04X}: {hx:<9} {txt}')
            pc += ln
        else:
            s = pc
            while pc < len(img) and pc not in seen: pc += 1
            for k in range(s, pc, 16):
                chunk = img[k:min(k+16, pc)]
                print(f'D{k:04X}: ' + ' '.join(f'{x:02x}' for x in chunk) + '  |' + ''.join(chr(x) if 32<=x<127 else '.' for x in chunk) + '|')
