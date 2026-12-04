import cv2, numpy as np, sys
V='C:/Users/spark/Desktop/Recording 2026-12-03 234615.mp4'
c=cv2.VideoCapture(V); fps=c.get(cv2.CAP_PROP_FPS)
F0,F1=int(7.3*fps),int(12.5*fps)
c.set(cv2.CAP_PROP_POS_FRAMES,F0)
frames=[]
for i in range(F0,F1):
    ok,f=c.read(); frames.append(cv2.cvtColor(f,cv2.COLOR_BGR2GRAY))
np.save('gray.npy',np.array(frames)); print(len(frames),fps)
