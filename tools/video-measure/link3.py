import numpy as np, sys, cv2
G=np.load('gray.npy').astype(np.int16); B0=np.load('blobs.npy',allow_pickle=True); fps=30.0; T0=7.3; TB=7.45
f=float(sys.argv[1]) if len(sys.argv)>1 else 1220.; h=1.8; yh=413.; xc=734.
keepi=[0]+[i+1 for i in range(len(G)-1) if np.abs(G[i+1]-G[i]).mean()>=0.3]
T=np.array([T0+i/fps for i in keepi])
def keep(x,y): return 345<x<632 and 535<y<720
B=[]
for i in keepi:
    b=B0[i]; b=np.array([p for p in b if keep(p[0],p[1])]) if len(b) else np.zeros((0,3))
    B.append(b if len(b) else np.zeros((0,3)))
def follow(i,j):
    best=[(i,B[i][j,0],B[i][j,1])]
    k=i+1
    if k>=len(B) or not len(B[k]): return best
    d=np.hypot(B[k][:,0]-best[0][1],B[k][:,1]-best[0][2])
    for j2 in np.argsort(d)[:3]:
        if d[j2]>25: break
        t=[best[0],(k,B[k][j2,0],B[k][j2,1])]; kk=k+1
        while kk<len(B) and len(B[kk]):
            (i0,x0,y0),(i1,x1,y1)=t[-2],t[-1]; r=(T[kk]-T[i1])/(T[i1]-T[i0])
            px,py=x1+(x1-x0)*r,y1+(y1-y0)*r
            dd=np.hypot(B[kk][:,0]-px,B[kk][:,1]-py); m=int(np.argmin(dd))
            if dd[m]>3.0: break
            t.append((kk,B[kk][m,0],B[kk][m,1])); kk+=1
        if len(t)>len(best): best=t
    return best
res=[]; seen=set()
for i in range(len(B)-5):
    for j in range(len(B[i])):
        if (i,j) in seen: continue
        tr=follow(i,j)
        if len(tr)<5: continue
        a=np.array(tr)
        if np.hypot(a[-1,1]-a[0,1],a[-1,2]-a[0,2])/(len(a)-1)<1.2: continue
        for (ii,x,y) in tr: seen.add((ii,int(np.argmin(np.hypot(B[ii][:,0]-x,B[ii][:,1]-y)))))
        res.append(a)
def ground(x,y):
    Z=f*h/(y-yh); return (x-xc)*Z/f, Z
# speed samples vs time since blast: speed over each 3-sample window (real time)
S=[]; L=[]
for a in res:
    t=T[a[:,0].astype(int)]; X,Z=ground(a[:,1],a[:,2])
    for k in range(0,len(a)-2,2):
        dt=t[k+2]-t[k]; S.append((t[k+1]-TB, np.hypot(X[k+2]-X[k],Z[k+2]-Z[k])/dt))
    x,y=a[:,1],a[:,2]; ym=(y[0]+y[-1])/2
    lat=abs((x[-1]-x[0])-((x[0]+x[-1])/2-xc)*(y[-1]-y[0])/(ym-yh))*h/(ym-yh)/(t[-1]-t[0])
    L.append((t[0]-TB,lat))
S=np.array(S); L=np.array(L)
print('tracks',len(res),' samples',len(S), ' f',f)
for lo in np.arange(0.5,4.0,0.5):
    s=S[(S[:,0]>=lo)&(S[:,0]<lo+0.5)]
    if len(s)>3: print('%.1f-%.1f s after blast: n %3d  speed median %.1f  p75 %.1f  p90 %.1f  max %.1f m/s'%(lo,lo+.5,len(s),*np.percentile(s[:,1],[50,75,90,100])))
print('sideways part only (no FOV needed):')
for lo in np.arange(0.5,4.0,0.5):
    s=L[(L[:,0]>=lo)&(L[:,0]<lo+0.5)]
    if len(s)>3: print('  %.1f-%.1f s: n %3d median %.1f p90 %.1f max %.1f'%(lo,lo+.5,len(s),*np.percentile(s[:,1],[50,90,100])))
# long tracks: speed profile
for a in sorted(res,key=len)[-6:]:
    t=T[a[:,0].astype(int)]; X,Z=ground(a[:,1],a[:,2])
    pr=[]
    for k in range(0,len(a)-4,4): pr.append('%.1fs:%.1f'%(t[k]-TB,np.hypot(X[k+4]-X[k],Z[k+4]-Z[k])/(t[k+4]-t[k])))
    print('track n%d  Z %.1f->%.1f m :'%(len(a),Z[0],Z[-1]),' '.join(pr))
img=cv2.cvtColor(np.load('gray.npy')[int((9.3-T0)*fps)].astype(np.uint8),cv2.COLOR_GRAY2BGR)
for a in res:
    t0=T[int(a[0,0])]-TB; col=(0,0,255) if t0<1.5 else (0,255,255) if t0<2.5 else (0,255,0)
    for k in range(len(a)-1): cv2.line(img,(int(a[k,1]),int(a[k,2])),(int(a[k+1,1]),int(a[k+1,2])),col,1)
    cv2.circle(img,(int(a[-1,1]),int(a[-1,2])),2,col,-1)
cv2.imwrite('tracks3.png',cv2.resize(img[520:730,330:650],None,fx=3,fy=3))
