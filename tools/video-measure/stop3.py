import numpy as np, sys
G=np.load('gray.npy').astype(np.float32); B=np.load('blobs.npy',allow_pickle=True); fps=30.; T0=7.3; TB=7.45
keepi=[0]+[i+1 for i in range(len(G)-1) if np.abs(G[i+1]-G[i]).mean()>=0.3]
lagS=float(sys.argv[1]) if len(sys.argv)>1 else 0.5
yy,xx=np.mgrid[-9:10,-9:10]; rr=np.hypot(yy,xx); core=rr<=1.5; ring=(rr>=6)&(rr<=9)
def contrast(g,x,y):
    x,y=int(round(x)),int(round(y)); p=g[y-9:y+10,x-9:x+10]
    return np.median(p[ring])-p[core].mean()
def reg(b):
    m=(b[:,0]>355)&(b[:,0]<622)&(b[:,1]>545)&(b[:,1]<715); return b[m]
def dmin(a,b): return np.hypot(a[:,None,0]-b[None,:,0],a[:,None,1]-b[None,:,1]).min(1)
old=reg(B[0])[:,:2]+np.array([-0.5,-0.9])
print('lag %.2f s;  t | old: still%% | new: n  still%%  (still = keeps >=60%% of its contrast)'%lagS)
out=[]
for i in keepi:
    t=T0+i/fps-TB
    if t<0.7 or t>4.4-lagS: continue
    j=min(keepi,key=lambda k:abs(k-(i+lagS*fps)))
    a=reg(B[i]); a=a[a[:,2]>=4]
    isold=dmin(a[:,:2],old)<2.5
    c0=np.array([contrast(G[i],x,y) for x,y,_ in a]); c1=np.array([contrast(G[j],x,y) for x,y,_ in a])
    ok=c0>15; still=(c1>=0.6*c0)
    so=still[isold&ok].mean() if (isold&ok).any() else np.nan; sn=still[~isold&ok].mean()
    out.append((t,so,sn,(~isold&ok).sum()))
out=np.array(out)
for lo in np.arange(0.75,4.4-lagS,0.25):
    s=out[(out[:,0]>=lo)&(out[:,0]<lo+0.25)]
    if len(s): print(' %.2f-%.2f | %3.0f%% | %3.0f  %3.0f%%  -> moving %3.0f%%'%(lo,lo+.25,100*np.nanmean(s[:,1]),s[:,3].mean(),100*s[:,2].mean(),100*(1-s[:,2].mean())))
