from pathlib import Path
import math
import re
import xml.etree.ElementTree as ET

ROOT=Path(__file__).resolve().parent
REPO=ROOT.parents[1]
OUTPUT=REPO/'src/use-cases'
OUTPUT.mkdir(parents=True,exist_ok=True)
from fontTools.ttLib import TTFont
from fontTools.pens.svgPathPen import SVGPathPen
from fontTools.pens.transformPen import TransformPen

NS='http://www.w3.org/2000/svg';ET.register_namespace('',NS)
INK='#1f1f1f';WHITE='#ffffff';BG='#f5f5f5';DOT='#d1d1d1'
# The orange family only (src/tokens.css). Durable Agents uses medium; in Real-time and Sharded the three shades
# tell clients A, B and C apart (CLIENTS), and each client's update or shard takes its shade.
ORANGE_LIGHT='#FFD581';ORANGE='#FEA700';ORANGE_DARK='#F46021'
CLIENTS=[ORANGE_LIGHT,ORANGE,ORANGE_DARK]
FONT=TTFont(str(REPO/'public/fonts/PaperMono-Regular.otf'))
GLYPHS=FONT.getGlyphSet();CMAP=FONT.getBestCmap();UPM=FONT['head'].unitsPerEm
# Scene timelines are in base seconds, timed to the hero animation (public/architecture/workerd-animated.svg
# at speed 2): a dot crosses one hop in HOP (5 units at 2x) and turns round after TURN (0.8 units at 2x). One
# loop is DURATION; PHASE starts the page mid-loop. SPEED plays everything that many times faster (the user
# asked for 2x the hero's pace), typing dots included.
HOP=2.5;TURN=.4
DURATION=14;PHASE=2
SPEED=2
def secs(t):return n(t/SPEED)+'s'
# Page SVGs draw the scene at SCENE_SCALE about the frame's centre, for room round it in the card; the
# background and dots stay full-bleed. Figma stills (--figma) are unscaled.
SCENE_SCALE=.95
W,H=640,360  # 16:9
# One stroke for every line, box and icon: 1px on screen at any size (vector-effect non-scaling-stroke), the
# weight of the landing's 1px rules. Figma ignores vector-effect, so --figma exports use FIGMA_STROKE instead:
# 1px divided by the 1512-wide card's panel scale (484/640), which looks the same at the native 640 wide.
FIGMA_STROKE=1.32
# Except a moving dot's outline: Chrome repaints a moving element with a non-scaling stroke every frame, so
# packets scale theirs, PACKET_STROKE, 1px on screen in the 1512-wide card.
PACKET_STROKE=FIGMA_STROKE/SCENE_SCALE
FIGMA=False
def ink_stroke():
    return dict(stroke=INK,stroke_width=n(FIGMA_STROKE)) if FIGMA else dict(stroke=INK,stroke_width='1',vector_effect='non-scaling-stroke')
# Typing indicator: one sine cycle per TYPE_PERIOD seconds, each dot a sixth of a cycle behind the last.
IDLE_RECORD=.25  # the saved record's fill opacity while memory is idle
TYPE_PERIOD=.84;TYPE_AMPLITUDE=3  # 1.2s at the old 20s loop, scaled with the loop (×0.7)

def n(x):return f'{x:.3f}'.rstrip('0').rstrip('.') or '0'
def el(p,tag,**a):return ET.SubElement(p,'{'+NS+'}'+tag,{k.replace('_','-'):str(v) for k,v in a.items()})
def group(p,name):return el(p,'g',id=name)
def rect(p,x,y,w,h,fill=WHITE,stroke=None):
    a=dict(x=n(x),y=n(y),width=n(w),height=n(h),fill=fill)
    if stroke:a.update(ink_stroke())
    return el(p,'rect',**a)
def line(p,pts):return el(p,'path',d='M'+'L'.join(n(x)+','+n(y) for x,y in pts),fill='none',stroke_linejoin='round',**ink_stroke())
def label(p,text,x,y,size=20,align='center'):
    gs=[CMAP.get(ord(c),'.notdef') for c in text];adv=[FONT['hmtx'][g][0] for g in gs]
    scale=size/UPM;w=sum(adv)*scale
    if align=='center':x-=w/2
    if align=='right':x-=w
    pen=SVGPathPen(GLYPHS,ntos=n);cursor=0
    for g,a in zip(gs,adv):
        GLYPHS[g].draw(TransformPen(pen,(scale,0,0,-scale,x+cursor*scale,y)));cursor+=a
    return el(p,'path',d=pen.getCommands(),fill=INK)
# Motion is CSS keyframes on opacity and transform only, which browsers run without repainting. The SVG as
# drawn is the still; the keyframes run only under prefers-reduced-motion: no-preference. ANIMS collects
# (element, {percent: declaration}, timing, duration, delay) for make() to write out.
ANIMS=[]
def keyframes(e,frames,timing='step-end',dur=DURATION,delay=-PHASE):
    # frames are (base seconds, declaration); a later frame at the same time wins, as in SMIL.
    ANIMS.append((e,{n(t/dur*100):d for t,d in frames},timing,dur,delay))
def fade(p,values,times):keyframes(p,[(t,f'opacity:{n(v)}') for t,v in zip(times,values)])
def show(p,start,end):fade(p,[0,1,0,0],[0,start,end,DURATION])
def state(p,x,y,w,h,color,name,opacity=1):
    # A box whose fill fades: the fill (no stroke) under the outline, so the outline stays put.
    fill=rect(p,x,y,w,h,color);fill.set('id',name)
    if opacity!=1:fill.set('opacity',n(opacity))
    rect(p,x,y,w,h,'none',INK)
    return fill
def head(p,tip,tail):
    dx=tip[0]-tail[0];dy=tip[1]-tail[1];dist=math.hypot(dx,dy);dx/=dist;dy/=dist
    pts=[tip,(tip[0]-7*dx+3.4*dy,tip[1]-7*dy-3.4*dx),(tip[0]-7*dx-3.4*dy,tip[1]-7*dy+3.4*dx)]
    el(p,'polygon',points=' '.join(n(x)+','+n(y) for x,y in pts),fill=INK)
def arrow(p,points,both=False):
    line(p,points);head(p,points[-1],points[-2])
    if both:head(p,points[0],points[1])
def packet(parent,name,ps,start,end,animated,color=INK,position=None):
    # A dot that crosses ps from start to end. The still shows it position along ps; None, only animated.
    if position is None and not animated:return
    g=group(parent,name);lengths=[math.dist(a,b) for a,b in zip(ps,ps[1:])];total=sum(lengths)
    x,y=ps[0];left=total*(position or 0)
    for a,b,length in zip(ps,ps[1:],lengths):
        if left<=length:
            f=left/length;x=a[0]+(b[0]-a[0])*f;y=a[1]+(b[1]-a[1])*f;break
        left-=length
    stroke=ink_stroke() if FIGMA else dict(stroke=INK,stroke_width=n(PACKET_STROKE))
    dot=el(g,'circle',r='4',fill=color,transform=f'translate({n(x)} {n(y)})',**stroke)
    if position is None:g.set('opacity','0')
    if animated:
        show(g,start,end)
        t=start;frames=[(0,ps[0]),(start,ps[0])]
        for b,length in zip(ps[1:],lengths):t+=(end-start)*length/total;frames.append((t,b))
        frames.append((DURATION,ps[-1]))
        keyframes(dot,[(t,f'transform:translate({n(x)}px,{n(y)}px)') for t,(x,y) in frames],'linear')

def user_tile(parent,name,cx,color):
    # The client in Real-time applications, from the user's scene: an 80x80 tile (64–144) in the client's colour
    # with a white head-and-shoulders avatar, label above; returns the middle of its bottom edge.
    g=group(parent,name)
    label(g,name.upper().replace('-',' '),cx,52,18)
    tile=rect(g,cx-40,64,80,80,color,INK);tile.set('id',name+'-state')
    el(g,'circle',cx=n(cx),cy='92',r='14',fill=WHITE,**ink_stroke())
    el(g,'path',d=f'M{n(cx+26)},124L{n(cx+28)},144H{n(cx-28)}L{n(cx-26)},124C{n(cx-10.6)},112.2 {n(cx+10.6)},112.2 {n(cx+26)},124Z',fill=WHITE,stroke_linejoin='round',**ink_stroke())
    return (cx,144)

def bubble(parent,x,y,w,h,animated):
    # Chat bubble (the client): white, tail from the bottom-left corner, three typing dots on its midline.
    g=group(parent,'Client')
    el(g,'path',d=f'M{n(x)},{n(y)}H{n(x+w)}V{n(y+h)}H{n(x+24)}L{n(x)},{n(y+h+24)}Z',fill=WHITE,stroke_linejoin='round',**ink_stroke())
    dots=group(g,'Typing-dots')
    for i in range(3):
        cx=x+w/2+(i-1)*16
        dot=el(dots,'rect',x=n(cx-3),y=n(y+h/2-3),width='6',height='6',fill=INK)
        if animated:
            # y = -A sin(2πt): eased between the peaks and the baseline, which is a close fit of a sine.
            keyframes(dot,[(f*TYPE_PERIOD,f'transform:translateY({n(v)}px)') for f,v in
                           [(0,0),(.25,-TYPE_AMPLITUDE),(.5,0),(.75,TYPE_AMPLITUDE),(1,0)]],
                      'cubic-bezier(.37,0,.63,1)',TYPE_PERIOD,-(TYPE_PERIOD-i*TYPE_PERIOD/6))
    return g

def bank(parent,name,cx,color):
    # The client in Sharded applications, from the user's scene: a columned building, 72 wide, 64–140 tall:
    # white roof (64–80), a band in the client's colour (80–92), four columns (92–124), white base (124–140).
    g=group(parent,name)
    label(g,name.upper().replace('-',' '),cx,52,18)
    x0,x1=cx-36,cx+36
    el(g,'path',d=f'M{n(cx)},64L{n(x1)},80H{n(x0)}Z',fill=WHITE,stroke_linejoin='round',**ink_stroke())
    band=rect(g,x0,80,72,12,color,INK);band.set('id',name+'-state')
    for dx in (8,26,46,64):line(g,[(x0+dx,92),(x0+dx,124)])
    rect(g,x0,124,72,16,WHITE,INK)
    return (cx,140)

def scene(root,kind,animated):
    boxes=group(root,'Entities');paths=group(root,'Connections');packets=group(root,'Traffic')
    if kind=='durable-agents':
        # Client bubble ↔ agent, which restores from and saves to its saved memory.
        # Boxes are 80–280 tall (body 160, label row 40); labels share one baseline, 267.
        # The request cycle, as the page copy describes it ("wake on the next message"; "an idle object holds no
        # memory or CPU; it is only its database"): the loop opens asleep with only the saved memory; a message
        # wakes the agent, which restores its memory, saves what changed, and replies only once the save has
        # landed (Durable Objects hold outgoing messages until storage writes are confirmed); idle, it sleeps again.
        message,restore,save,reply=0,HOP,2*HOP+TURN,3*HOP+2*TURN  # each step a hop, turning round after TURN
        sleep_at=DURATION-2
        bubble(boxes,24,152,80,56,animated)
        label(boxes,'CLIENT',64,267,18)
        arrow(paths,[(104,180),(184,180)],True)
        agent=group(boxes,'Agent');rect(agent,184,80,168,200,WHITE,INK)
        live=state(agent,184,80,168,160,ORANGE,'Live-state')
        if animated:
            # Empty while asleep; the live memory fills when the restore lands and empties when it sleeps.
            fade(live,[0,1,0,0],[0,restore+HOP,sleep_at,DURATION])
            sleep=group(agent,'Sleeping-label');sleep.set('opacity','0');label(sleep,'ASLEEP',268,166,18)
            fade(sleep,[1,0,1,1],[0,message+HOP,sleep_at,DURATION])
        label(agent,'AGENT',268,267,18)
        memory=group(boxes,'Memory');rect(memory,448,80,168,200,WHITE,INK)
        # Saved memory is only active while it's used: full colour as the restore leaves it and from when the save
        # lands, for half a hop; otherwise idle, the record faint (IDLE_RECORD) so it's clear the memory persists.
        record=state(memory,448,120,168,40,ORANGE,'Saved-state',IDLE_RECORD)
        if animated:
            fade(record,[IDLE_RECORD,1,IDLE_RECORD,1,IDLE_RECORD,IDLE_RECORD],
                 [0,restore,restore+HOP,save+HOP,save+HOP+HOP/2,DURATION])
        line(memory,[(448,200),(616,200)]);line(memory,[(448,240),(616,240)])
        label(memory,'SAVED MEMORY',532,267,18)
        # Both arrows meet the saved record (120–160): save goes in above its middle, restore comes out below,
        # labels outside the pair, so no row divider lines up with an arrow.
        arrow(paths,[(352,132),(448,132)]);label(paths,'SAVE',400,120,16)
        arrow(paths,[(448,148),(352,148)]);label(paths,'RESTORE',400,172,16)
        # Still: the end of a cycle, the reply on its way back to the client with the saved memory idle again.
        packet(packets,'Reply',[(184,180),(104,180)],reply,reply+HOP,animated,WHITE,.5)
        packet(packets,'Message',[(104,180),(184,180)],message,message+HOP,animated,WHITE)
        packet(packets,'Restore-state',[(448,148),(352,148)],restore,restore+HOP,animated,ORANGE)
        packet(packets,'Save-state',[(352,132),(448,132)],save,save+HOP,animated,ORANGE)
    elif kind=='real-time-applications':
        ports=[]
        # From the user's scene: three user tiles joined by one bus, a two-way arrow down to the shared room.
        for i,x in enumerate([48,248,448]):ports.append(user_tile(boxes,'Client-'+chr(65+i),x+72,CLIENTS[i]))
        # Client A sends the update, so the room and every copy of the update take A's shade.
        update=CLIENTS[0]
        # Drawn like a shard (Sharded applications): 144 wide, its 72-tall body in the sender's shade, label row below.
        room=group(boxes,'Shared-room');rect(room,248,216,144,112,WHITE,INK)
        state_=state(room,248,216,144,72,update,'Room-state')
        if animated:fade(state_,[0,1,1,0],[0,1+HOP,DURATION-2,DURATION])
        label(room,'SHARED ROOM',320,315,18)
        # A single shared bus makes the many-to-one relationship explicit.
        line(paths,[(120,184),(520,184)])
        # Arrowheads where the lines meet the clients and the room; the bus joint is a plain junction.
        for port in ports:arrow(paths,[(port[0],184),port])
        arrow(paths,[(320,184),(320,216)])
        incoming=[ports[0],(120,184),(320,184),(320,216)]
        packet(packets,'One-update',incoming,1,1+HOP,animated,update,.5)
        for i,port in enumerate(ports):
            back=[(320,216),(320,184),(port[0],184),port]
            packet(packets,f'Update-to-{i+1}',back,1+HOP+TURN,1+2*HOP+TURN,animated,update,None if i==0 else .65)
    else:
        # From the user's scene: a bank per client over its own shard, joined by a two-way arrow.
        for i,(x,color) in enumerate(zip([48,248,448],CLIENTS)):
            port=bank(boxes,'Client-'+chr(65+i),x+72,color)
            g=group(boxes,'Shard-'+chr(65+i))
            rect(g,x,216,144,112,WHITE,INK)
            rect(g,x,216,144,72,color,INK)
            label(g,'SHARD '+chr(65+i),x+72,315,18)
            arrow(paths,[port,(port[0],216)],True)
            start=1+i*HOP  # each column a hop behind the last
            packet(packets,f'Client-{i+1}-request',[port,(port[0],216)],start,start+HOP,animated,color,[.7,.3,.5][i])
            packet(packets,f'Client-{i+1}-response',[(port[0],216),port],start+HOP+TURN,start+2*HOP+TURN,animated,WHITE)

ITEMS=[
 ('durable-agents','Durable Agents','A message from the client wakes the agent, which restores its memory, saves what changed, then replies; idle, the agent sleeps empty while its saved memory stays.'),
 ('real-time-applications','Real-time applications','Three clients share one room: one update goes to the room, then out to all three clients.'),
 ('sharded-applications','Sharded applications','Three clients, each with its own Durable Object shard; matching shades of orange pair each client with its shard.')]

def scaled(g):
    # The scene at SCENE_SCALE about the frame's centre (non-scaling strokes stay 1px).
    inner=el(g,'g',transform=f'translate({n(W*(1-SCENE_SCALE)/2)} {n(H*(1-SCENE_SCALE)/2)}) scale({n(SCENE_SCALE)})')
    return inner

def make(kind,title,description,animated):
    ANIMS.clear()
    svg=ET.Element('{'+NS+'}svg',{'width':str(W),'height':str(H),'viewBox':f'0 0 {W} {H}','role':'img','aria-labelledby':kind+'-title '+kind+'-description'})
    el(svg,'title',id=kind+'-title').text=title;el(svg,'desc',id=kind+'-description').text=description
    rect(svg,0,0,W,H,BG)
    dots=group(svg,'Background-dots')
    for y in range(8,H,16):
        for x in range(8,W,16):el(dots,'circle',cx=x,cy=y,r='.5',fill=DOT)
    scene(group(svg,'Scene') if FIGMA else scaled(group(svg,'Scene')),kind,animated)
    for e in svg.iter():
        if 'id' in e.attrib and not e.get('id').startswith(kind+'-'):e.set('id',kind+'-'+e.get('id'))
    # Inlined in the landing, so every id and keyframes name starts with the kind.
    css=[];rules=[]
    for i,(e,frames,timing,dur,delay) in enumerate(ANIMS):
        if 'id' not in e.attrib:e.set('id',f'{kind}-motion-{i}')
        css.append(f'@keyframes {kind}-{i}{{'+''.join(f'{p}%{{{d}}}' for p,d in sorted(frames.items(),key=lambda f:float(f[0])))+'}')
        rules.append(f'#{e.get("id")}{{animation:{kind}-{i} {secs(dur)} {timing} {secs(delay)} infinite}}')
    if ANIMS:el(svg,'style').text=''.join(css)+'@media(prefers-reduced-motion:no-preference){'+''.join(rules)+'}'
    return svg

for kind,title,description in ITEMS:
    (OUTPUT/(kind+'.svg')).write_text(ET.tostring(make(kind,title,description,True),encoding='unicode'))
import sys
if '--figma' in sys.argv:
    # Stills for Figma (no vector-effect): python build.py --figma DIR
    FIGMA=True;out=Path(sys.argv[sys.argv.index('--figma')+1]).expanduser();out.mkdir(parents=True,exist_ok=True)
    for kind,title,description in ITEMS:(out/(kind+'.svg')).write_text(ET.tostring(make(kind,title,description,False),encoding='unicode'))
    FIGMA=False
    print(f'Wrote three Figma stills to {out}.')
print('Built three SVGs.')
