// Turns a PPSSPP texture pack (.png or DXT5 .dds) into one file of ETC2 textures the handheld's GPU reads
// Build: gcc -O3 -pthread hdpack.c -o hdpack (needs stb_image.h, from SDL or github.com/nothings/stb)
// Use: hdpack PACK_FOLDER OUT.aether 512 THREADS
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
// SDL ships a stb_image.h with its own names for these
#define SDL_SetError(...) 0
#define stbi__is_16_main(s) 0
#define stbi__info_main(...) 0
#define stbi__load_and_postprocess_16bit(...) 0
#define Uint8 uint8_t
#define Uint16 uint16_t
#define Sint16 int16_t
#define Uint32 uint32_t
#define Sint32 int32_t
#define SDL_MAX_SINT32 0x7FFFFFFF
#define SDL_MIN_SINT32 (-0x7FFFFFFF - 1)
#define SDL_MAX_UINT32 0xFFFFFFFFu
#define SDL_MAX_SINT16 0x7FFF
#define SDL_MIN_SINT16 (-0x8000)
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "stb_image.h"
typedef uint8_t u8; typedef uint32_t u32;
static int cl(int v){return v<0?0:v>255?255:v;}
static void dxt5(const u8*b,u8 o[16][4]){int a[8]={b[0],b[1]};if(a[0]>a[1])for(int i=1;i<7;i++)a[i+1]=((7-i)*a[0]+i*a[1])/7;else{for(int i=1;i<5;i++)a[i+1]=((5-i)*a[0]+i*a[1])/5;a[6]=0;a[7]=255;}
 uint64_t ab=0;for(int i=0;i<6;i++)ab|=(uint64_t)b[2+i]<<8*i;u32 c0=b[8]|b[9]<<8,c1=b[10]|b[11]<<8,ci=b[12]|b[13]<<8|b[14]<<16|(u32)b[15]<<24;int c[4][3];u32 cc[2]={c0,c1};
 for(int i=0;i<2;i++){int r=cc[i]>>11,g=cc[i]>>5&63,l=cc[i]&31;c[i][0]=r<<3|r>>2;c[i][1]=g<<2|g>>4;c[i][2]=l<<3|l>>2;}for(int k=0;k<3;k++){c[2][k]=(2*c[0][k]+c[1][k])/3;c[3][k]=(c[0][k]+2*c[1][k])/3;}
 for(int i=0;i<16;i++){int q=ci>>2*i&3;for(int k=0;k<3;k++)o[i][k]=c[q][k];o[i][3]=a[ab>>3*i&7];}}
static const int TB[8][2]={{2,8},{5,17},{9,29},{13,42},{18,60},{24,80},{33,106},{47,183}};
// pixels column by column, as ETC counts them
static long sub(const u8 p[16][4],const int*ix,const int*base,int*tab,u32*sel){long best=1e15;for(int t=0;t<8;t++){int m[4]={TB[t][0],TB[t][1],-TB[t][0],-TB[t][1]};long e=0;u32 s=0;for(int i=0;i<8&&e<best;i++){const u8*q=p[ix[i]];long be=1e15;int bk=0;for(int k=0;k<4;k++){int dr=cl(base[0]+m[k])-q[0],dg=cl(base[1]+m[k])-q[1],db=cl(base[2]+m[k])-q[2];long d=(3L*dr*dr+6L*dg*dg+db*db)*(q[3]?1+q[3]:1);if(d<be)be=d,bk=k;}e+=be;s|=(u32)bk<<2*i;}if(e<best)best=e,*tab=t,*sel=s;}return best;}
static void etc(const u8 p[16][4],u8*o){long best=1e16;for(int fl=0;fl<2;fl++){int ix[2][8],n[2]={0,0};for(int x=0;x<4;x++)for(int y=0;y<4;y++){int h=fl?y>>1:x>>1;ix[h][n[h]++]=y*4+x;}
 float av[2][3];for(int h=0;h<2;h++){float w=0;av[h][0]=av[h][1]=av[h][2]=0;for(int i=0;i<8;i++){const u8*q=p[ix[h][i]];float a=1+q[3];w+=a;for(int k=0;k<3;k++)av[h][k]+=a*q[k];}for(int k=0;k<3;k++)av[h][k]/=w;}
 for(int df=0;df<2;df++){int mx=df?31:15,qb[2][3],tab[2];u32 sel[2];long e=0;
  for(int h=0;h<2;h++){long be=1e15;int c0[3];for(int k=0;k<3;k++)c0[k]=(int)(av[h][k]*mx/255+.5f);
   for(int t=0;t<7;t++){int c[3],b[3],tt=0;u32 ss=0;static const int D[7][3]={{0,0,0},{1,1,1},{-1,-1,-1},{1,0,0},{0,1,0},{0,0,1},{0,-1,0}};int bad=0;for(int k=0;k<3;k++){c[k]=c0[k]+D[t][k];if(c[k]<0||c[k]>mx)bad=1;if(df&&h){int d=c[k]-qb[0][k];if(d<-4)c[k]=qb[0][k]-4;if(d>3)c[k]=qb[0][k]+3;}b[k]=df?c[k]<<3|c[k]>>2:c[k]*17;}if(bad)continue;long r=sub(p,ix[h],b,&tt,&ss);if(r<be){be=r;memcpy(qb[h],c,sizeof c);tab[h]=tt;sel[h]=ss;}}e+=be;}
  if(e<best){best=e;u32 hi=0,lo=0;for(int k=0;k<3;k++){int s=24-8*k;hi|=df?(u32)qb[0][k]<<(s+3)|(u32)((qb[1][k]-qb[0][k])&7)<<s:(u32)qb[0][k]<<(s+4)|(u32)qb[1][k]<<s;}hi|=(u32)tab[0]<<5|(u32)tab[1]<<2|df<<1|fl;
   for(int h=0;h<2;h++)for(int i=0;i<8;i++){int px=ix[h][i],x=px&3,y=px>>2,bi=x*4+y,k=sel[h]>>2*i&3;lo|=(u32)(k>>1)<<(16+bi)|(u32)(k&1)<<bi;}
   for(int i=0;i<4;i++){o[i]=hi>>(24-8*i);o[4+i]=lo>>(24-8*i);}}}}}
static const signed char EA[16][8]={{-3,-6,-9,-15,2,5,8,14},{-3,-7,-10,-13,2,6,9,12},{-2,-5,-8,-13,1,4,7,12},{-2,-4,-6,-13,1,3,5,12},{-3,-6,-8,-12,2,5,7,11},{-3,-7,-9,-11,2,6,8,10},{-4,-7,-8,-11,3,6,7,10},{-3,-5,-8,-11,2,4,7,10},{-2,-6,-8,-10,1,5,7,9},{-2,-5,-8,-10,1,4,7,9},{-2,-4,-8,-10,1,3,7,9},{-2,-5,-7,-10,1,4,6,9},{-3,-4,-7,-10,2,3,6,9},{-1,-2,-3,-10,0,1,2,9},{-4,-6,-8,-9,3,5,7,8},{-3,-5,-7,-9,2,4,6,8}};
static void eac(const u8 p[16][4],u8*o){int mn=255,mxx=0;for(int i=0;i<16;i++){int a=p[i][3];if(a<mn)mn=a;if(a>mxx)mxx=a;}if(mn==mxx){o[0]=mn;o[1]=0x10|13;/* table 13 has a 0 at index 4 */uint64_t v=0;for(int i=0;i<16;i++)v=v<<3|4;for(int i=0;i<6;i++)o[2+i]=v>>(40-8*i);return;}
 long best=1e15;for(int t=0;t<16;t++){int r=EA[t][7]-EA[t][3],m0=(mxx-mn+r-1)/r;for(int m=m0>1?m0-1:1;m<=m0+1&&m<16;m++)for(int s=-1;s<=1;s++){int b=cl(mn-EA[t][3]*m+s*m/2);long e=0;uint64_t v=0;for(int x=0;x<4&&e<best;x++)for(int y=0;y<4;y++){int a=p[y*4+x][3],be=1<<30,bk=0;for(int k=0;k<8;k++){int d=cl(b+EA[t][k]*m)-a;d*=d;if(d<be)be=d,bk=k;}e+=be;v=v<<3|bk;}if(e<best){best=e;o[0]=b;o[1]=m<<4|t;for(int i=0;i<6;i++)o[2+i]=v>>(40-8*i);}}}}
typedef struct{char hash[9],file[400];u8*out;u32 size,w,h,nl,fmt,dup;}Job;static Job J[2000];static int nj,cap;static int at;static pthread_mutex_t M=PTHREAD_MUTEX_INITIALIZER;
static u8*half(u8*a,int w,int h,int*nw,int*nh){*nw=w>1?w/2:1;*nh=h>1?h/2:1;u8*o=malloc(*nw**nh*4);for(int y=0;y<*nh;y++)for(int x=0;x<*nw;x++){int s[4]={0},W=0,A=0;for(int j=0;j<2;j++)for(int i=0;i<2;i++){int xx=2*x+i<w?2*x+i:w-1,yy=2*y+j<h?2*y+j:h-1;u8*q=a+(yy*w+xx)*4;int al=q[3]+1;W+=al;A+=q[3];for(int k=0;k<3;k++)s[k]+=q[k]*al;}u8*d=o+(y**nw+x)*4;for(int k=0;k<3;k++)d[k]=(s[k]+W/2)/W;d[3]=(A+2)/4;}return o;}
static void pack(Job*j,u8*a,u32 w,u32 h,int opaque);
static void one(Job*j){if(strlen(j->file)>4&&!strcasecmp(j->file+strlen(j->file)-4,".png")){int x,y,c;u8*a=stbi_load(j->file,&x,&y,&c,4);if(!a||x>8192||y>8192){fprintf(stderr,"missing or odd %s\n",j->file);free(a);return;}int o=1;for(size_t i=0;i<(size_t)x*y;i++)if(a[i*4+3]!=255){o=0;break;}pack(j,a,x,y,o);return;}FILE*f=fopen(j->file,"rb");if(!f&&strstr(j->file,"hdremaster/Kratos/")){char q[900];char*k=strstr(j->file,"Kratos/");snprintf(q,900,"%.*sExtra Skins/Chains of Olympus hd/%s",(int)(k-j->file),j->file,k+7);f=fopen(q,"rb");if(f)fprintf(stderr,"from extra skins: %s\n",k+7);}if(!f){fprintf(stderr,"missing %s\n",j->file);return;}fseek(f,0,2);long n=ftell(f);rewind(f);u8*d=malloc(n);if(fread(d,1,n,f)!=n){fclose(f);return;}fclose(f);u32 h=*(u32*)(d+12),w=*(u32*)(d+16),mc=*(u32*)(d+28);if(n<128||memcmp(d,"DDS ",4)||memcmp(d+84,"DXT5",4)||!w||!h||w>8192||h>8192){fprintf(stderr,"odd file %s\n",j->file);free(d);return;}if(!mc)mc=1;
 size_t o=128;while((w>cap||h>cap)&&mc>1){o+=(size_t)((w+3)/4)*((h+3)/4)*16;w=w>1?w/2:1;h=h>1?h/2:1;mc--;}if(o+(size_t)((w+3)/4)*((h+3)/4)*16>n){fprintf(stderr,"short %s\n",j->file);free(d);return;}
 u8*a=malloc((size_t)w*h*4);int opaque=1;for(u32 y=0;y<h;y+=4)for(u32 x=0;x<w;x+=4){u8 b[16][4];dxt5(d+o,b);o+=16;for(int i=0;i<16;i++)if(y+i/4<h&&x+i%4<w){memcpy(a+((y+i/4)*w+x+i%4)*4,b[i],4);if(b[i][3]!=255)opaque=0;}}free(d);pack(j,a,w,h,opaque);}
static void pack(Job*j,u8*a,u32 w,u32 h,int opaque){
 while(w>cap||h>cap){int nw,nh;u8*q=half(a,w,h,&nw,&nh);free(a);a=q;w=nw;h=nh;}
 j->w=w;j->h=h;j->fmt=opaque?1:2;int bs=opaque?8:16;size_t tot=0;int nl=0;for(u32 x=w,y=h;;x=x>1?x/2:1,y=y>1?y/2:1){tot+=(size_t)((x+3)/4)*((y+3)/4)*bs;nl++;if(x==1&&y==1)break;}j->out=malloc(tot);j->size=tot;j->nl=nl;u8*q=j->out;
 for(int l=0;l<nl;l++){for(u32 y=0;y<h;y+=4)for(u32 x=0;x<w;x+=4){u8 b[16][4];for(int i=0;i<16;i++){u32 xx=x+i%4<w?x+i%4:w-1,yy=y+i/4<h?y+i/4:h-1;memcpy(b[i],a+(yy*w+xx)*4,4);}if(!opaque){eac(b,q);q+=8;}etc(b,q);q+=8;}int nw,nh;u8*z=half(a,w,h,&nw,&nh);free(a);a=z;w=nw;h=nh;}free(a);}
static void*w(void*u){for(;;){pthread_mutex_lock(&M);int i=at<nj?at++:-1;pthread_mutex_unlock(&M);if(i<0)return 0;if(J[i].dup==~0u)one(J+i);}}
static int cmp(const void*a,const void*b){u32 x=*(u32*)a,y=*(u32*)b;return x<y?-1:x>y;}
int main(int c,char**v){cap=atoi(v[3]);char p[500];snprintf(p,500,"%s/textures.ini",v[1]);FILE*f=fopen(p,"rb");char l[600];while(f&&fgets(l,600,f)){char h[40],n[400];if(l[0]=='#'||sscanf(l," %24[0-9a-fA-F] = %399[^\r\n]",h,n)!=2||strlen(h)!=24)continue;int k=strlen(n);while(k&&n[k-1]<=32)n[--k]=0;if(strstr(n,"..")||n[0]=='/')continue;Job*j=0;for(int i=0;i<nj;i++)if(!strcasecmp(J[i].hash,h+16))j=J+i;if(!j)j=J+nj++;for(int i=0;i<9;i++)j->hash[i]=h[16+i]|32*(h[16+i]!=0);snprintf(j->file,400,"%s/%s",v[1],n);j->dup=~0u;}
 for(int i=0;i<nj;i++)for(int k=0;k<i;k++)if(J[k].dup==~0u&&!strcmp(J[i].file,J[k].file)){J[i].dup=k;break;}
 pthread_t t[64];int nt=atoi(v[4]);for(int i=0;i<nt;i++)pthread_create(t+i,0,w,0);for(int i=0;i<nt;i++)pthread_join(t[i],0);
 int n=0,o=0;static struct{u32 hash,fmt_nl;uint16_t w,h;u32 size;uint64_t off;}E[2000];static uint64_t of[2000];uint64_t pos=0;for(int i=0;i<nj;i++)if(J[i].out&&J[i].dup==~0u){of[i]=pos;pos+=(J[i].size+4095)&~4095;o+=J[i].fmt==1;}
 int cnt=0;for(int i=0;i<nj;i++)if(J[J[i].dup==~0u?i:J[i].dup].out)cnt++;uint64_t base=(16+cnt*24+4095)&~4095ull;for(int i=0;i<nj;i++){int s=J[i].dup==~0u?i:J[i].dup;if(!J[s].out)continue;E[n].hash=strtoul(J[i].hash,0,16);E[n].fmt_nl=J[s].fmt|J[s].nl<<8;E[n].w=J[s].w;E[n].h=J[s].h;E[n].size=J[s].size;E[n].off=base+of[s];n++;}
 qsort(E,n,24,cmp);f=fopen(v[2],"wb");u32 hd[4]={0x31585441,n,24,0};fwrite(hd,16,1,f);fwrite(E,24,n,f);for(int i=0;i<nj;i++)if(J[i].out&&J[i].dup==~0u){fseek(f,base+of[i],0);fwrite(J[i].out,1,J[i].size,f);}fseek(f,0,2);while(ftell(f)<base+pos)fputc(0,f);printf("%d names, %d without see-through parts, %ld MB, entry %d bytes\n",n,o,ftell(f)>>20,(int)sizeof E[0]);fclose(f);
 if(c>5){/* a picture of one, decoded again, to compare */}}
