# cvbs-decode with fixed levels for MarvinRawCapture luma: CVBS_IRE0 / CVBS_HZ_IRE (demod units) replace
# the per-field auto sync measurement. Usage: python cvbs_fixed.py BLANK_CODE TIP_CODE <cvbs-decode args>
import sys
from cvbsdecode import process, main as cmain
blank, tip = float(sys.argv[1]), float(sys.argv[2])
del sys.argv[1:3]
# measured: with the default levels a u8 code c decodes to TBC 369 + 171.75 c; TBC = 16384 + 376.32 IRE
# and IRE = (demod - 4257143) / 11428.57, so demod(c) = 3770763 + 5216.3 c
demod = lambda c: 3770763.0 + 5216.3 * c
ire0 = demod(blank)
hz_ire = (demod(blank) - demod(tip)) / 42.857142857142854
# one correction step, measured on the first decode (blank came out at 14791, tip at 421)
db = ire0 + hz_ire * (14791 - 16384) / 376.32
dt = ire0 + hz_ire * (421 - 16384) / 376.32
ire0, hz_ire = db, (db - dt) / 42.857142857142854
_init = process.CVBSDecodeInner.__init__
def init(self, *a, **k):
    _init(self, *a, **k)
    self.DecoderParams["ire0"] = ire0
    self.DecoderParams["hz_ire"] = hz_ire
process.CVBSDecodeInner.__init__ = init
print("fixed levels: ire0 %.0f hz_ire %.1f" % (ire0, hz_ire), file=sys.stderr)
sys.exit(cmain.main())
