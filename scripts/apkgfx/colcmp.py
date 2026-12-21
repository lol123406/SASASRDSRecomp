"""Check that APK track render geometry sits in DS world space: for a sample of DS collision vertices (tc),
distance to the nearest APK render vertex. Usage: python -I scripts/apkgfx/colcmp.py [apk_track_name ...]
(extract tracks first: scripts/analysis/apk_packres.py <apk> extract extract/apk_pack tracks/). See docs/APK_FOREST_FORMAT.md."""
import sys,math,random,os
H=os.path.dirname(os.path.abspath(__file__)); sys.path.insert(0,os.path.join(H,'..','analysis')); sys.path.insert(0,H)
import track_tc as T, forest as F
PAIRS0=[('arena_houseofthedead','HOTD_arena'),('arena_seasidehill','SeasideHill_arena'),('arena_supermonkeyball','Monkey_Arena'),
('billyhatcher_iciclevalley','BH_easy'),('billyhatcher_lavalair','BH_Hard'),('casinopark_bingoparty','CP_Hard'),
('finalfortress_thunderdeck','FF_hard'),('finalfortress_turbineloop','ff_easy'),('houseofthedead_deadlyroute','HOTD_hard'),
('houseofthedead_sewerscrapes','HOTD_Medium'),('jetsetradio_highwayzero','JSRF_hard'),('jetsetradio_shibuyadowntown','JSRF_easy'),
('samba_jumpparade','SDA_medium'),('samba_rockycoaster','SDA_hard'),('samba_sunshinetour','SDA_easy'),('seasidehill_oceanruin','SSH_easy'),
('seasidehill_whalelagoon','SSH_medium'),('supermonkeyball_monkeytarget','SMB_hard'),('supermonkeyball_treetops','SMB_easy')]
PAIRS=[p for p in PAIRS0 if p[0] in sys.argv[1:]] or PAIRS0
for a,dn in PAIRS:
    d,t,se=T.load(dn); V=t['verts']; s=8/4096
    P=[tuple(c*s for c in V[tr[0]]) for tr in t['tris']]
    fo=F.Forest('extract/apk_pack/tracks/%s.sif'%a)
    G={}
    for f in fo.forests:
        for tree in f['trees']:
            for bi,b in enumerate(tree.branches):
                W=tree.world[bi]
                for lod,mesh in b.meshes[:1]:
                    for p in mesh.prims:
                        for v in p.stream.pos:
                            x=W[0][0]*v[0]+W[0][1]*v[1]+W[0][2]*v[2]+W[0][3]
                            y=W[1][0]*v[0]+W[1][1]*v[1]+W[1][2]*v[2]+W[1][3]
                            z=W[2][0]*v[0]+W[2][1]*v[1]+W[2][2]*v[2]+W[2][3]
                            G.setdefault((int(x//64),int(z//64)),[]).append((x,y,z))
    random.seed(2); S=random.sample(P,min(300,len(P))); ds=[]
    for q in S:
        cx,cz=int(q[0]//64),int(q[2]//64); best=1e9
        for i in (-1,0,1):
            for j in (-1,0,1):
                for g in G.get((cx+i,cz+j),()):
                    dd=math.dist(g,q)
                    if dd<best: best=dd; bv=(round(g[0]-q[0],1),round(g[1]-q[1],1),round(g[2]-q[2],1))
        ds.append(best)
        if len(sys.argv)>1 and len(ds)<25: print(bv)
    ds.sort()
    print('%-30s %-18s exact %3d%%  p25 %.2f median %.2f'%(a,dn,100*sum(x<0.5 for x in ds)//len(ds),ds[len(ds)//4],ds[len(ds)//2]),flush=True)
