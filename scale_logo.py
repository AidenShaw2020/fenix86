from PIL import Image
import sys
w,h,x,y,a,b=map(int,sys.argv[3:])
with Image.open(sys.argv[1]) as src:
    logo=src.convert('RGBA').crop((x,y,x+a,y+b)).resize((w,h),Image.Resampling.LANCZOS)
    canvas=Image.new('RGB',(w,h),'white')
    canvas.paste(logo,mask=logo.getchannel('A'))
    canvas.save(sys.argv[2])
