"""Render the layered, unmasked Y mark and a rounded launch asset."""
from pathlib import Path
from PIL import Image, ImageDraw
from math import sqrt
root=Path(__file__).resolve().parents[1]
dest=root/'AppScope/resources/base/media'
entry=root/'entry/src/main/resources/base/media'
blue='#1064F5'
# Wing tips share a baseline. The negative space separates the two paths at small sizes.
shapes=[('#83F6E2',[(235,265),(370,265),(494,440),(414,550),(217,298)]),
        ('#FFFFFF',[(660,265),(795,265),(811,296),(593,574),(593,701),(430,793),(430,576)])]
scale=4
layer=Image.new('RGBA',(1024*scale,)*2)
draw=ImageDraw.Draw(layer)
svg=['<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1024 1024">',f'<rect width="1024" height="1024" fill="{blue}"/>']
for color,points in shapes:
    # Round polygon corners with quadratic curves
    path=[]; poly=[]
    for i,(x,y) in enumerate(points):
        radius=([12,25,8,8,12] if len(points)==5 else [24,10,10,20,19,19,17])[i]
        def offset(p):
            dx,dy=p[0]-x,p[1]-y
            d=radius/sqrt(dx*dx+dy*dy)
            return x+dx*d,y+dy*d
        a,b=offset(points[i-1]), offset(points[(i+1)%len(points)])
        path.append(f'{"M" if i==0 else "L"}{a[0]:.2f} {a[1]:.2f} Q{x} {y} {b[0]:.2f} {b[1]:.2f}')
        for j in range(33):
            t=j/32
            poly.append(tuple(round(scale*((1-t)**2*m+2*t*(1-t)*n+t*t*l)) for m,n,l in zip(a,(x,y),b)))
    draw.polygon(poly,fill=color)
    svg.append(f'<path fill="{color}" d="{" ".join(path)} Z"/>')
(root/'design/ylsvpn_icon.svg').write_text('\n'.join(svg+['</svg>','']))
def down(im,n):
    return im.resize((n,n),Image.Resampling.LANCZOS)
down(layer,1024).save(dest/'foreground.png',optimize=True)
bg=Image.new('RGB',(1024,1024),blue)
bg.save(dest/'background.png',optimize=True)
base=Image.new('RGBA',layer.size,blue)
base.alpha_composite(layer)
for f in (dest/'app_icon.png',entry/'app_icon.png'):
    down(base.convert('RGB'),192).save(f,optimize=True)
mask=Image.new('L',layer.size)
ImageDraw.Draw(mask).rounded_rectangle((0,0,4095,4095),radius=940,fill=255)
base.putalpha(mask)
down(base,384).save(entry/'icon.png',optimize=True)
down(base,256).save(root/'design/ylsVPN.png')
