import cv2, numpy as np
G=np.load('gray.npy'); T0=7.3; fps=30.0
# camera steadiness: compare a static patch (left pillar / building) between frames
ref=G[0][100:400,380:600].astype(float)
for i in range(0,len(G),15):
    d=np.abs(G[i][100:400,380:600].astype(float)-ref).mean(); print('t %.2f  diff %.1f'%(T0+i/fps,d))
k=cv2.getStructuringElement(cv2.MORPH_ELLIPSE,(15,15))
out=[]
for i,g in enumerate(G):
    bh=cv2.morphologyEx(g,cv2.MORPH_BLACKHAT,k)
    m=(bh>28).astype(np.uint8)
    m[:515]=0                      # ground only
    n,lab,st,cen=cv2.connectedComponentsWithStats(m)
    pts=[(cen[j][0],cen[j][1],st[j][4]) for j in range(1,n) if 3<=st[j][4]<=80]
    out.append(np.array(pts) if pts else np.zeros((0,3)))
np.save('blobs.npy',np.array(out,dtype=object),allow_pickle=True)
print('blobs per frame', [len(o) for o in out[::10]])
