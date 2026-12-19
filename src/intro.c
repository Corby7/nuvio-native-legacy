#include "intro.h"
#include "net.h"
#include "js.h"
#include <ctype.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

// An online marker whose episode length is further than this from the file's
// was timed on another cut.
#define BASIS_TOLERANCE 0.10
// ...and one that ends this far past the file's end, likewise.
#define END_SLACK_S     3.0
// A credits marker with no length of its own (IntroDB's) must end near the
// file's end: within this share of it, and never less than FOREIGN_MIN_S
// (room for a post-credits scene). MEASURED: The Office 3x01 on IntroDB has its
// outro at 21:29-22:16, timed on the ~22-min broadcast cut; on the ~30-min
// Extended cut that put Up next 8 minutes before the end.
#define FOREIGN_SHARE   0.10
#define FOREIGN_MIN_S   180.0
// A named Opening or Recap chapter outside this range is not one: a "Prologue"
// of ten minutes is part of the episode.
#define SHORT_MIN_S     5.0
#define SHORT_MAX_S     360.0
// Credits start in the later part of an episode; a chapter called "Ending"
// before this share of it is a story beat.
#define CREDITS_FROM    0.40
#define MAX_CANDIDATES  16

static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static IntroCandidate net[MAX_CANDIDATES];
static int nNet;
static IntroChunk fileChunks[3];
static int nFile;
static double duration;
static unsigned generation;

// --- IntroDB ------------------------------------------------------------------

int intro_parse(const char *j,IntroChunk *out,int max){
  const char *names[]={"intro","recap","outro"};
  int kinds[]={INTRO_OPENING,INTRO_SUMMARY,INTRO_CREDITS},n=0;
  if(!j||!out||max<1)return 0;
  for(int i=0;i<3&&n<max;i++){
    char key[24];
    const char *p,*f;
    double a,b;
    snprintf(key,sizeof key,"\"%s\"",names[i]);
    p=strstr(j,key);if(!p)continue;
    p=strchr(p,':');if(!p)continue;
    p++;while(*p==' '||*p=='\t')p++;
    if(*p!='{')continue;
    f=js_end(p);
    a=js_num(p,f,"start_sec",-1);b=js_num(p,f,"end_sec",-1);
    if(a>=0&&b>a)out[n++]=(IntroChunk){a,b,kinds[i]};
  }
  return n;
}

// --- AniSkip --------------------------------------------------------------------

int intro_aniskip_parse(const char *j,IntroCandidate *out,int max){
  const char *body,*end,*e;
  int n=0;
  if(!j||!out||max<1)return 0;
  body=j;end=j+strlen(j);
  if(!js_flag(body,end,"found",0))return 0;
  for(e=js_array(body,end,"results");e&&n<max;e=js_next(js_end(e))){
    const char *f=js_end(e),*iv;
    char type[16]="";
    double a=-1,b=-1;
    int kind=0;
    if(!f)break;
    js_text(e,f,"skipType",type,sizeof type);
    if(!strcmp(type,"op")||!strcmp(type,"mixed-op"))kind=INTRO_OPENING;
    else if(!strcmp(type,"ed")||!strcmp(type,"mixed-ed"))kind=INTRO_CREDITS;
    else if(!strcmp(type,"recap"))kind=INTRO_SUMMARY;
    iv=strstr(e,"\"interval\"");
    if(iv&&iv<f&&(iv=strchr(iv,'{'))&&iv<f){
      const char *ivEnd=js_end(iv);
      a=js_num(iv,ivEnd,"startTime",-1);b=js_num(iv,ivEnd,"endTime",-1);
    }
    if(kind&&a>=0&&b>a){
      out[n].c=(IntroChunk){a,b,kind};
      out[n].basis=js_num(e,f,"episodeLength",0);
      n++;
    }
  }
  return n;
}

// THE LENGTHLESS MARKERS COME FROM ANOTHER CUT when their credits end well before
// the file does: the whole set is then dropped, the opening too, since a longer
// cut's cold open moves it as well (a wrong Skip jumps into the episode).
static int lengthlessForeign(const IntroCandidate *cand,int n,double dur){
  double room=dur*FOREIGN_SHARE;
  if(room<FOREIGN_MIN_S)room=FOREIGN_MIN_S;
  for(int i=0;i<n;i++)
    if(cand[i].basis<=0&&cand[i].c.kind==INTRO_CREDITS&&dur-cand[i].c.end>room)return 1;
  return 0;
}

int intro_pick(const IntroCandidate *cand,int n,int kind,double dur,IntroChunk *out){
  int best=-1,foreign=dur>0&&lengthlessForeign(cand,n,dur);
  double bestGap=1e18;
  for(int i=0;i<n;i++){
    const IntroCandidate *c=&cand[i];
    double gap;
    if(c->c.kind!=kind)continue;
    if(foreign&&c->basis<=0)continue;
    if(dur>0){
      if(c->c.start>=dur||c->c.end>dur+END_SLACK_S)continue;
      if(c->basis>0&&fabs(c->basis-dur)>BASIS_TOLERANCE*dur)continue;
      // A candidate that names no length ranks behind every one that matches.
      gap=c->basis>0?fabs(c->basis-dur):1e9;
    }else gap=i;          // no length to compare with yet: the first
    if(gap<bestGap){bestGap=gap;best=i;}
  }
  if(best<0)return 0;
  *out=cand[best].c;
  return 1;
}

// --- chapters -------------------------------------------------------------------

// Lowercase copy, for matching names.
static void lower(const char *s,char *d,size_t n){
  size_t i=0;
  for(;s&&s[i]&&i+1<n;i++)d[i]=(char)tolower((unsigned char)s[i]);
  d[i]=0;
}

// "op", "op1", "op:", "op - ..." but not "opera" or "option".
static int shortName(const char *t,const char *abbr){
  size_t k=strlen(abbr);
  if(strncmp(t,abbr,k))return 0;
  return !t[k]||isdigit((unsigned char)t[k])||t[k]==' '||t[k]==':'||t[k]=='-'||t[k]=='.';
}

enum { CH_NONE, CH_OPENING, CH_RECAP, CH_CREDITS, CH_PREVIEW };

static int chapterKind(const char *title){
  char t[64];
  lower(title,t,sizeof t);
  if(shortName(t,"op")||strstr(t,"opening")||!strncmp(t,"intro",5)||strstr(t," intro")||
     strstr(t,"theme song"))return CH_OPENING;
  if(strstr(t,"recap")||strstr(t,"previously")||strstr(t,"summary"))return CH_RECAP;
  if(strstr(t,"preview")||strstr(t,"next episode")||strstr(t,"next time"))return CH_PREVIEW;
  if(shortName(t,"ed")||strstr(t,"ending")||strstr(t,"credits")||strstr(t,"outro")||
     strstr(t,"closing"))return CH_CREDITS;
  return CH_NONE;
}

int intro_from_chapters(const MkvChapter *ch,int n,double dur,IntroChunk *out,int max){
  int k=0,haveOpening=0,haveRecap=0,credits=-1;
  if(!ch||!out||max<1)return 0;
  for(int i=0;i<n&&k<max;i++){
    int kind=chapterKind(ch[i].title);
    double a=ch[i].start,b=ch[i].end;
    if(kind==CH_NONE)continue;
    if(b<=a)b=i+1<n?ch[i+1].start:dur;
    if(b<=a)continue;                     // the last chapter of a file of unknown length
    if(kind==CH_OPENING||kind==CH_RECAP){
      int *have=kind==CH_OPENING?&haveOpening:&haveRecap;
      if(*have||b-a<SHORT_MIN_S||b-a>SHORT_MAX_S)continue;
      *have=1;
      out[k++]=(IntroChunk){a,b,kind==CH_OPENING?INTRO_OPENING:INTRO_SUMMARY};
      continue;
    }
    if(dur>0&&a<CREDITS_FROM*dur)continue;
    if(credits<0){
      credits=k;
      out[k++]=(IntroChunk){a,b,INTRO_CREDITS};
    }else if(fabs(a-out[credits].end)<1.0){
      // Ending then Preview, back to back: the credits run on through it, so
      // the Up next card stays up and skipping lands on the next episode.
      out[credits].end=b;
    }
  }
  return k;
}

// --- state --------------------------------------------------------------------

// The chunks in force, one per kind at most: the file's chapter, else the best
// online candidate. Under `lock`.
static int merged(IntroChunk *out){
  static const int kinds[]={INTRO_OPENING,INTRO_SUMMARY,INTRO_CREDITS};
  int n=0;
  for(int i=0;i<3;i++){
    int found=0;
    for(int f=0;f<nFile;f++)
      if(fileChunks[f].kind==kinds[i]){out[n++]=fileChunks[f];found=1;break;}
    if(!found&&intro_pick(net,nNet,kinds[i],duration,&out[n]))n++;
  }
  return n;
}

void intro_set_duration(double s){
  pthread_mutex_lock(&lock);
  if(s>0)duration=s;
  pthread_mutex_unlock(&lock);
}

void intro_file_chapters(const MkvChapter *ch,int n,double dur){
  IntroChunk v[3];
  int k=intro_from_chapters(ch,n,dur,v,3);
  pthread_mutex_lock(&lock);
  memcpy(fileChunks,v,(size_t)k*sizeof *v);nFile=k;
  // A fresh file with nothing to say also forgets the last file's length.
  duration=dur>0?dur:(n?duration:0);
  pthread_mutex_unlock(&lock);
  if(n){
    static const char *const name[]={"","opening","recap","credits"};
    printf("[intro] file: %d chapter(s), %d marker(s)",n,k);
    for(int i=0;i<k;i++)printf(" | %s %.0f-%.0fs",name[v[i].kind],v[i].start,v[i].end);
    for(int i=0;i<n&&i<8;i++)printf(" | ch \"%s\" %.0fs",ch[i].title,ch[i].start);
    printf("\n");fflush(stdout);
  }
}

void intro_off(void){
  pthread_mutex_lock(&lock);
  generation++;nNet=0;nFile=0;duration=0;
  pthread_mutex_unlock(&lock);
}

int intro_active(double pos,double *end,int *kind){
  IntroChunk m[3];
  int n,ok=0;
  pthread_mutex_lock(&lock);
  n=merged(m);
  pthread_mutex_unlock(&lock);
  for(int i=0;i<n;i++)
    if(pos>=m[i].start&&pos<m[i].end){
      if(end)*end=m[i].end;
      if(kind)*kind=m[i].kind;
      ok=1;break;
    }
  return ok;
}

double intro_credits_start(void){
  IntroChunk m[3];
  int n;
  pthread_mutex_lock(&lock);
  n=merged(m);
  pthread_mutex_unlock(&lock);
  for(int i=0;i<n;i++)if(m[i].kind==INTRO_CREDITS)return m[i].start;
  return -1;
}

int intro_chunks(IntroChunk *out,int max){
  IntroChunk m[3];
  int n;
  pthread_mutex_lock(&lock);
  n=merged(m);
  pthread_mutex_unlock(&lock);
  if(n>max)n=max;
  memcpy(out,m,(size_t)n*sizeof *out);
  return n;
}

// --- requests -------------------------------------------------------------------

typedef struct { char id[32]; int season,episode; unsigned g; } Request;

// Kitsu to MAL, remembered for the session: every episode of a show asks again.
static struct { long kitsu,mal; } kitsuMal[16];
static int nKitsuMal;

static long malOfKitsu(long kitsu){
  char url[200],*j,text[24]="";
  long mal=0;
  pthread_mutex_lock(&lock);
  for(int i=0;i<nKitsuMal;i++)if(kitsuMal[i].kitsu==kitsu)mal=kitsuMal[i].mal;
  pthread_mutex_unlock(&lock);
  if(mal)return mal;
  snprintf(url,sizeof url,"https://kitsu.io/api/edge/anime/%ld/mappings"
           "?filter%%5BexternalSite%%5D=myanimelist/anime",kitsu);
  j=net_download(url,12);
  if(j&&js_text(j,j+strlen(j),"externalId",text,sizeof text))mal=strtol(text,NULL,10);
  free(j);
  if(mal>0){
    pthread_mutex_lock(&lock);
    kitsuMal[nKitsuMal%16].kitsu=kitsu;kitsuMal[nKitsuMal%16].mal=mal;nKitsuMal++;
    pthread_mutex_unlock(&lock);
  }
  return mal;
}

static void *download(void *u){
  Request *p=u;
  IntroCandidate v[MAX_CANDIDATES];
  int n=0;
  const char *source="none";
  if(!strncmp(p->id,"tt",2)){
    char url[256],*j;
    IntroChunk c[3];
    int k;
    snprintf(url,sizeof url,"https://api.introdb.app/segments?imdb_id=%.*s&season=%d&episode=%d",
             (int)strcspn(p->id,":"),p->id,p->season,p->episode);
    j=net_download(url,12);
    k=j?intro_parse(j,c,3):0;
    free(j);
    for(int i=0;i<k;i++){v[n].c=c[i];v[n].basis=0;n++;}
    source="IntroDB";
  }else{
    long mal=0;
    if(!strncasecmp(p->id,"mal:",4))mal=strtol(p->id+4,NULL,10);
    else if(!strncasecmp(p->id,"kitsu:",6)){
      long kitsu=strtol(p->id+6,NULL,10);
      if(kitsu>0)mal=malOfKitsu(kitsu);
    }
    if(mal>0){
      char url[300],*j;
      snprintf(url,sizeof url,"https://api.aniskip.com/v2/skip-times/%ld/%d"
               "?types%%5B%%5D=op&types%%5B%%5D=ed&types%%5B%%5D=recap"
               "&types%%5B%%5D=mixed-op&types%%5B%%5D=mixed-ed&episodeLength=0",mal,p->episode);
      j=net_download(url,12);
      n=j?intro_aniskip_parse(j,v,MAX_CANDIDATES):0;
      free(j);
      source="AniSkip";
    }
  }
  pthread_mutex_lock(&lock);
  if(p->g==generation){memcpy(net,v,(size_t)n*sizeof *v);nNet=n;}
  pthread_mutex_unlock(&lock);
  printf("[intro] %s: %d marker(s)\n",source,n);fflush(stdout);
  free(p);
  return NULL;
}

void intro_request(const char *id,int season,int episode){
  Request *p;
  pthread_t thread;
  int known=id&&(!strncmp(id,"tt",2)||!strncasecmp(id,"mal:",4)||!strncasecmp(id,"kitsu:",6));
  pthread_mutex_lock(&lock);
  generation++;nNet=0;
  pthread_mutex_unlock(&lock);
  if(!known||season<1||episode<1)return;
  p=calloc(1,sizeof*p);
  if(!p)return;
  snprintf(p->id,sizeof p->id,"%s",id);
  p->season=season;p->episode=episode;
  pthread_mutex_lock(&lock);p->g=generation;pthread_mutex_unlock(&lock);
  if(pthread_create(&thread,NULL,download,p)==0)pthread_detach(thread);else free(p);
}
