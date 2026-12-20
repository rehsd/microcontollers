import re, sys
from PIL import ImageFont, Image, ImageDraw
def render(path,size,h,base,wide=False):
    f=ImageFont.truetype(path,size); out=[];advs=[]
    W=32 if wide else 16
    for c in range(32,127):
        ch=chr(c); a=round(f.getlength(ch)); advs.append(a)
        im=Image.new('1',(40,h),0); d=ImageDraw.Draw(im); d.fontmode='1'
        d.text((0,base),ch,font=f,fill=1,anchor='ls')
        for y in range(h):
            v=0
            for x in range(W):
                if im.getpixel((x,y)): v|=(1<<(W-1))>>x
            out.append(v)
    return advs,out
if __name__=='__main__' and len(sys.argv)==1:
    src=open('/home/claude/pad/gfx_data.c').read()
    adv=[int(x) for x in re.search(r'font_ui_adv\[95\] = \{(.*?)\}',src).group(1).split(',')]
    r=re.search(r'font_ui_rows\[95 \* 14\] = \{(.*?)\};',src,re.S).group(1)
    rows=[int(x,16) for x in re.findall(r'0x([0-9A-Fa-f]+)',r)]
    for size in (10,11,12):
        a2,r2=render('/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf',size,14,11)
        print(size, sum(rows[i]==r2[i] for i in range(len(rows))), len(rows), sum(a==b for a,b in zip(adv,a2)))

def gen():
    D='/usr/share/fonts/truetype/dejavu/'
    specs=[('ui14','DejaVuSans.ttf',14,False),('ui14_bold','DejaVuSans-Bold.ttf',14,False),('mono14','DejaVuSansMono.ttf',14,True),
           ('ui17','DejaVuSans.ttf',17,False),('ui17_bold','DejaVuSans-Bold.ttf',17,False),('mono17','DejaVuSansMono.ttf',17,True),
           ('ui20','DejaVuSans.ttf',20,False),('ui20_bold','DejaVuSans-Bold.ttf',20,False),('mono20','DejaVuSansMono.ttf',20,True)]
    o=['// Larger fonts for programs (gfx.h): DejaVu Sans, Sans Bold and Sans Mono at',
       '// 14, 17 and 20 px, rendered without smoothing like font_ui (11 px). Generated',
       '// with PIL (tools: fontgen.py). DejaVu: Bitstream Vera license (free to use,',
       '// modify and embed; rendering to bitmaps is allowed).','','#include <stddef.h>','#include <stdint.h>','#include "gfx.h"','']
    for name,fn,s,mono in specs:
        f=ImageFont.truetype(D+fn,s); asc,desc=f.getmetrics(); h=asc+desc
        advs,_=render(D+fn,s,h,asc,True)
        inkmax=max(f.getbbox(chr(c),anchor='ls')[2] for c in range(33,127))
        fixed=max(advs) if mono else 0
        wide=max(advs)>16 or inkmax>16
        advs,rows=render(D+fn,s,h,asc,wide)
        typ='uint32_t' if wide else 'uint16_t'
        if not mono: o.append('static const uint8_t font_%s_adv[95] = {%s};'%(name,','.join(map(str,advs))))
        o.append('static const %s font_%s_rows[95 * %d] = {'%(typ,name,h))
        fmt='0x%08X' if wide else '0x%04X'
        for i in range(95): o.append('    '+','.join(fmt%v for v in rows[i*h:(i+1)*h])+',')
        o.append('};')
        adv='NULL' if mono else 'font_%s_adv'%name
        r16='NULL' if wide else 'font_%s_rows'%name
        r32=', font_%s_rows'%name if wide else ''
        o.append('const gfx_font_t font_%s = { %d, %d, 32, 95, %d, %s, %s%s };'%(name,h,asc,fixed,adv,r16,r32)); o.append('')
        print(name,h,asc,fixed,wide,file=sys.stderr)
    open('/home/claude/pad/gfx_fonts.c','w').write('\n'.join(o))
if len(sys.argv)>1 and sys.argv[1]=='gen': gen()
