/* Build-time only. Reuse the menu renderer to prepare native BGRX sprites.
 * No drawing or sampling of the source textures is necessary on the phone. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "mi9-textures.h"

static uint32_t artwork[TEXTURE_WORDS], surface[2340*1080];
#define MI9_FB surface
#define BLACK 0xff000000u

/* Keep the reference at native scale. Centre the OS pair and anchor the
 * two smaller controls to the bottom, independently of panel aspect ratio. */
static void sprite(unsigned off, unsigned x, unsigned y, unsigned w, unsigned h)
{
    for (unsigned j=0;j<h;j++)
        for (unsigned i=0;i<w;i++)
            MI9_FB[(y+j)*1080+x+i]=BLACK | artwork[off+j*w+i];
}
static uint32_t plate(unsigned x, unsigned y, unsigned width)
{
    /* Use the original corner coverage; the centre is uniform. */
    if (x>=width/2) x=width-1-x;
    if (y>=width/2) y=width-1-y;
    return BLACK | artwork[CORNER+(y<20?y:20)*21+(x<20?x:20)];
}
/* The supplied icon is centred at (96,90) in the 186x174 texture.
 * Sample only the 90x110 drive at 2x, with a one-texel black/grey border.
 * Its matte is #232323. Preserve the dark lip and its native corner coverage. */
static uint32_t texel(unsigned x,unsigned y,uint32_t bg)
{
    uint32_t p=artwork[IOS_DISK+y*186+x] | BLACK;
    unsigned v=(p>>8)&255;
    if (v<=35) return bg;
    unsigned edge=y<=40?188: y>=138?110:0;
    if (edge && v<edge && (x<=60 || x>=131 || y==144)) {
        int delta=((int)(bg&255)-35)*(int)(edge-v)/(int)(edge-35);
        p+=delta*0x010101;
    }
    return p;
}
static uint32_t android_texel(unsigned x,unsigned y,uint32_t bg)
{
    uint32_t p=artwork[ANDROID_LOGO+303*y+x];
    unsigned a=p>>24;
    if (a==255) return p;
    if (!a) return bg;
    uint32_t result=BLACK;
    for (unsigned k=0;k<=16;k+=8) {
        unsigned v=((p>>k)&255)*a+(bg&255)*(255-a);
        result|=((v+127)/255)<<k;
    }
    return result;
}
static uint32_t icon_pixel(unsigned disk,unsigned x,unsigned y,uint32_t bg)
{
    uint32_t tl,tr,bl,br;
    unsigned u,v,a,b;
    if (disk) {
        if (x<53 || x>234 || y<33 || y>254) return bg;
        u=2*x+95; v=2*y+71;
        a=u&3; b=v&3;
        u>>=2; v>>=2;
        tl=texel(u,v,bg); tr=texel(u+1,v,bg);
        bl=texel(u,v+1,bg); br=texel(u+1,v+1,bg);
    } else {
        /* Left icon, scaled to 4/5, centred on the tile. */
        if (x<23 || x>=265 || y<71 || y>=217) return bg;
        u=5*(x-23)+1; v=5*(y-71)+1;
        a=u&3; b=v&3;
        u>>=2; v>>=2;
        tl=android_texel(u,v,bg); tr=android_texel(u+1,v,bg);
        bl=android_texel(u,v+1,bg); br=android_texel(u+1,v+1,bg);
    }
    uint32_t result=BLACK;
    for (unsigned k=0;k<=16;k+=8) {
        unsigned top=((tl>>k)&255)*(4-a)+((tr>>k)&255)*a;
        unsigned bottom=((bl>>k)&255)*(4-a)+((br>>k)&255)*a;
        result|=((top*(4-b)+bottom*b+8)>>4)<<k;
    }
    return result;
}
static void draw(unsigned focus)
{
    for (unsigned disk=0;disk<2;disk++) {
        unsigned left=239+314*disk;
        for (int j=0;j<288;j++) {
            volatile uint32_t *dst=MI9_FB+(1005+j)*1080+left;
            for (int i=0;i<288;i++) {
                uint32_t bg=focus==disk ? plate(i,j,288) : BLACK;
                dst[i]=icon_pixel(disk,i,j,bg);
            }
        }
        sprite(LABELS+disk*288*32,left,1302,288,32);
        for (unsigned i=0;i<96*96;i++)
            MI9_FB[(1330+i/96)*1080+left+96+i%96]=BLACK | (focus==disk?artwork[ARROW+i]:0);
    }
    for (unsigned i=0;i<268*96;i++) {
        unsigned x=i%268, y=i/268;
        uint32_t p=BLACK | artwork[ACTIONS+i];
        if ((focus==2 && x<96) || (focus==3 && x>=172)) {
            uint32_t bg=plate(x<96?x:x-172,y,96);
            unsigned v=(bg&255)+((p&255)*(255-(bg&255))+127)/255;
            p=BLACK | v*0x010101;
        }
        MI9_FB[(2166+y)*1080+406+x]=p;
    }

}


static unsigned words;
static FILE *binary;
static void emit(const char *name,unsigned i,unsigned x,unsigned y,unsigned w,unsigned h)
{
    if ((x&1) || (w&3) || x+w>1080 || y+h>2340) exit(2);
    printf("#define %s%u %uu\n",name,i,words);
    for (unsigned j=0;j<h;j++)
        if (fwrite(surface+1080*(y+j)+x,4,w,binary)!=w) exit(3);
    words+=w*h;
}
int main(void)
{
    FILE *src=fopen("mi9-textures.bin","rb");
    if (!src || fread(artwork,4,TEXTURE_WORDS,src)!=TEXTURE_WORDS) return 1;
    fclose(src);
    binary=fopen("mi9-art.bin","wb");
    if (!binary) return 2;
    for (unsigned i=0;i<1080*2340;i++) surface[i]=BLACK;
    for (unsigned d=0;d<2;d++) {
        unsigned x=238+314*d;
        draw(d);
        emit("ACTIVE",d,x,1005,292,288);
        emit("CAPTION",d,x+88,1308,112,20);
        if (!d) emit("POINTER",0,342,1336,84,84);
        draw(1-d);
        emit("IDLE",d,x,1005,292,288);
        emit("NORMAL",d,406+172*d,2166,96,96);
        draw(d+2);
        emit("PRESSED",d,406+172*d,2166,96,96);
    }
    printf("#define ART_WORDS %uu\n",words);
    return fclose(binary)!=0;
}
