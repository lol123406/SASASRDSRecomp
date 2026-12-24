"""Road height of an APK track (full and _low model) against the DS collision floor, at three points
across every DS nav point. Big offsets = Sumo reshaped the course there (or the road is blended /
the collision is water: blended primitives are left out, so look at a picture before concluding).
Usage: python -I scripts/apkgfx/roadcmp.py <apk_name> <DS_folder> [v]   (v = list nav:offset on the centre line)
tc triangles: v0 = position, v1 / v2 = edge vectors from it (all x 8 / 4096)."""
import sys,os
H=os.path.dirname(os.path.abspath(__file__)); sys.path[:0]=[H,os.path.join(H,'..','analysis')]
import track_tc as T, forest as F
apk,ds=sys.argv[1:3]; verbose=len(sys.argv)>3
def grid(L):
  G={}
  for t in L:
    x=[p[0] for p in t[0]]; z=[p[2] for p in t[0]]
    if max(x)-min(x)>30000 or max(z)-min(z)>30000: continue
    for i in range(int(min(x)//256),int(max(x)//256)+1):
      for j in range(int(min(z)//256),int(max(z)//256)+1): G.setdefault((i,j),[]).append(t)
  return G
def ys(G,x,z):
  o=[]
  for (a,b,c),i in G.get((int(x//256),int(z//256)),()):
    de=(b[2]-c[2])*(a[0]-c[0])+(c[0]-b[0])*(a[2]-c[2])
    if abs(de)<1e-6: continue
    u=((b[2]-c[2])*(x-c[0])+(c[0]-b[0])*(z-c[2]))/de; v=((c[2]-a[2])*(x-c[0])+(a[0]-c[0])*(z-c[2]))/de; w=1-u-v
    if min(u,v,w)>=-1e-4: o.append((u*a[1]+v*b[1]+w*c[1],i))
  return o
d,t,se=T.load(ds); s=8/4096; V=[tuple(c*s for c in v) for v in t['verts']]
D=[]
for tr in t['tris']:
  if tr[6]&255==0xFE: continue
  a,e,f=(V[i] for i in tr[:3]); D.append(((a,tuple(map(sum,zip(a,e))),tuple(map(sum,zip(a,f)))),0))
D=grid(D)
def model(n):
  A=[]
  for f in F.Forest('extract/apk_pack/tracks/%s.sif'%n).forests:
   for ti,tree in enumerate(f['trees']):
    for bi,b in enumerate(tree.branches):
      W=tree.world[bi]
      for lod,mesh in b.meshes:
        for pi,p in enumerate(mesh.prims):
          if p.material and p.material.mode>=2: continue
          P=[tuple(W[i][0]*v[0]+W[i][1]*v[1]+W[i][2]*v[2]+W[i][3] for i in range(3)) for v in p.stream.pos]
          for k in range(0,len(p.indices),3): A.append((tuple(P[j] for j in p.indices[k:k+3]),(ti,bi,pi)))
  return grid(A)
out=[]
for n in (apk,apk+'_low'):
  if not os.path.exists('extract/apk_pack/tracks/%s.sif'%n): out.append(n+' none'); continue
  G=model(n); bad=[];tot=0;miss=0
  for k,p in enumerate(t['nav']):
    x,y,z=[c/4096 for c in p[:3]]; sx,sz=p[6]/4096,p[8]/4096; w=min(p[9]/2,100)
    for l in (-.7,0,.7):
      X,Z=x+sx*w*l,z+sz*w*l
      dy=[q[0] for q in ys(D,X,Z) if abs(q[0]-y)<120]
      if not dy: continue
      dy=min(dy,key=lambda q:abs(q-y)); tot+=1
      a=[q[0]-dy for q in ys(G,X,Z)]
      if not a: miss+=1; continue
      e=min(a,key=abs)
      if abs(e)>8: bad.append((k,l,round(e),round(X),round(Z)))
  out.append('%-34s samples %d nothing %d off>8: %d  >20: %d'%(n,tot,miss,len(bad),sum(abs(b[2])>20 for b in bad)))
  if verbose: out.append(' '.join('%d:%d'%(b[0],b[2]) for b in bad if b[1]==0))
print('\n'.join(out))
