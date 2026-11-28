/* host test bench for touch_pad.c: #include the file under test */
#include TOUCH_SRC
#include <assert.h>
#include <sys/time.h>

/* ---- stubs ---- */
unsigned char *stbi_load_from_memory(const unsigned char *b, int l, int *x, int *y, int *c, int r){return NULL;}
void stbi_image_free(void *p){free(p);}
int xbox_InputControllerPresent(void){return 0;}
void xbox_InputTouchUsed(void){}
void SDL_AddEventWatch(SDL_EventFilter f, void *u){}
SDL_Window *SDL_GetWindowFromID(uint32_t id){return NULL;}
void SDL_GetWindowSize(SDL_Window *w,int *a,int *b){}
int g_menu_raw = 0;
int g_cut=0;
int ngb_touch_menu_auto(void){ return g_menu_raw; }
int ngb_touch_cutscene_auto(void){ return g_cut; }
static NgbPic pics[256]; static char pic_names[256][64]; static int npics;
static const NgbPic *mkpic(const char *name){
    for(int i=0;i<npics;i++) if(!strcmp(pic_names[i],name)) return &pics[i];
    int i=npics++; snprintf(pic_names[i],64,"%s",name);
    unsigned h=5381; for(const char*p=name;*p;p++) h=h*33+*p;
    int W=192; pics[i].w=pics[i].h=W; pics[i].px=malloc(W*W*4);
    for(int y=0;y<W;y++)for(int x=0;x<W;x++){ uint8_t*q=pics[i].px+(y*W+x)*4;
        double dx=x-W/2.0+.5, dy=y-W/2.0+.5; int in = dx*dx+dy*dy < (W*0.45)*(W*0.45);
        q[0]=(h>>0)&255; q[1]=(h>>8)&255; q[2]=(h>>16)&255; q[3]= in ? 255 : 0; }
    return &pics[i];
}
const NgbPic *ngb_gp_touch(const char *p){ return mkpic(p); }
const NgbPic *ngb_gp_prompt(const char *p){ return mkpic(p); }

static double now_s(void){struct timeval t;gettimeofday(&t,0);return t.tv_sec+t.tv_usec*1e-6;}

#define W 1200
#define H 540
static uint32_t bufA[W*H], bufB[W*H], gpu[W*H], ref[W*H];
static uint32_t *bufs[2]={bufA,bufB};
static unsigned serial_;           /* the presenter's s_layer.serial */
static int gpu_valid;
static size_t uploaded_px;

/* what present_sdl.c's layer_draw does with the picture */
static int present(int f)
{
    unsigned serial = gpu_valid ? serial_ : 0;
    uint32_t ow, oh;
    if (!nv2a_overlay_picture(W,H,bufs[f],2560u*1440u,&ow,&oh,&serial)) return 0;
    if (!gpu_valid || serial != serial_) {
        int box[64][4];
        int n = gpu_valid ? nv2a_overlay_changed(box,64) : -1;
        if (n < 0 || n > 64) { memcpy(gpu,bufs[f],sizeof gpu); uploaded_px += (size_t)W*H; }
        else for(int i=0;i<n;i++){ for(int y=box[i][1];y<box[i][3];y++) memcpy(gpu+y*W+box[i][0],bufs[f]+y*W+box[i][0],4*(box[i][2]-box[i][0])); uploaded_px += (size_t)(box[i][2]-box[i][0])*(box[i][3]-box[i][1]); }
        serial_ = serial; gpu_valid = 1; return 1;
    }
    return 0;
}

#ifdef ORIG
int nv2a_overlay_changed(int (*b)[4], int m){return -1;}
#endif
#ifndef ORIG
static int compare_reference(void)
{
    /* a full redraw of the same state in another buffer */
    uint32_t *keep_px = s_px; bool kv = s_render_valid;
    s_render_valid = false; s_px = ref; draw_all();
    s_px = keep_px; s_render_px = s_comp; s_render_valid = kv;
    long bad = 0; for (size_t i=0;i<(size_t)W*H;i++) if (gpu[i]!=ref[i]) bad++;
    return (int)bad;
}
#endif

static void lock_set_stick(float x,float y){ s_stick[0][0]=x; s_stick[0][1]=y; s_down[LSTICK]= (x!=0||y!=0); s_serial++; }

int main(void)
{
    /* 1. the lit-sprite cache bug */
    {
        char buf[48];
        snprintf(buf,sizeof buf,"%s","button_x_lit"); const Sprite *sx = sprite(buf); 
        snprintf(buf,sizeof buf,"%s","button_a_lit"); const Sprite *sa = sprite(buf);
        snprintf(buf,sizeof buf,"%s","button_b_lit"); const Sprite *sb = sprite(buf);
        int same_ab = sa == sb, same_ax = sa == sx;
        int px_ax = sa->px && sx->px && !memcmp(sa->px, sx->px, 16);
        printf("lit cache: A==X sprite? %s ; A==B sprite? %s ; A px == X px? %s\n", same_ax?"YES (bug)":"no", same_ab?"YES (bug)":"no", px_ax?"YES (bug)":"no");
    }
    pthread_once(&s_layout_once, layout_init);
    /* 2. frames */
    g_menu_raw = 0;
    present(0); present(1);
    double t0 = now_s(); int frames = 600; int bad_total = 0;
    uploaded_px = 0;
    for (int i=0;i<frames;i++){
        float a = i*0.21f;
        lock_set_stick(cosf(a)*0.9f, sinf(a)*0.9f);
        if (i%7==0) { s_down[BA] = !s_down[BA]; s_serial++; }
        if (i%11==0) { s_down[BX] = !s_down[BX]; s_serial++; }
        if (i%13==0) { s_down[BY] = !s_down[BY]; s_serial++; }
        if (i%5==0) { s_dpad = (i/5)%2 ? XBOX_GAMEPAD_DPAD_UP|XBOX_GAMEPAD_DPAD_RIGHT : 0; s_down[DPAD_ID] = s_dpad != 0; s_serial++; }
        present(i&1);
#if !defined(ORIG) && !defined(NOREF)
        bad_total += compare_reference();
#endif
    }
    double dt = now_s()-t0;
    printf("%d frames: %.2f ms/frame (incl. reference check if new), uploaded %.1f Mpx total (%.2f Mpx/frame; full frame = %.2f Mpx)\n", frames, dt*1000/frames, uploaded_px/1e6, uploaded_px/1e6/frames, (double)W*H/1e6);
#ifndef ORIG
    printf("pixel mismatches vs full redraw: %d\n", bad_total);
    /* 3. profile switch: debounce + fade */
    uploaded_px = 0;
    int was = s_layout_menu;
    g_menu_raw = 1; present(0);
    printf("after raw=MENU immediately: layout_menu=%d (was %d) -> debounced\n", s_layout_menu, was);
    double t1=now_s(); int fade_frames=0, first=-1;
    while (now_s()-t1 < 0.6) { usleep(8000); present(fade_frames&1); if (s_layout_menu && first<0) first = (int)((now_s()-t1)*1000); if (s_layout_transition) fade_frames++; }
    printf("switched to MENU after %d ms, fade frames %d, transition_active_now=%d\n", first, fade_frames, s_layout_transition);
    int bad = 0; present(0); present(1); bad += compare_reference();
    printf("post-fade mismatches vs full redraw: %d\n", bad);
    /* flicker: raw toggles faster than the debounce -> no switch */
    int sw0 = s_layout_menu; int switches=0; 
    for (int i=0;i<40;i++){ g_menu_raw = !g_menu_raw; usleep(20000); present(i&1); if (s_layout_menu!=sw0) {switches++; sw0=s_layout_menu;} }
    printf("flicker test (raw toggles every 20 ms for 0.8 s): profile switches = %d\n", switches);
    g_menu_raw = 0; for (int i=0;i<30;i++){usleep(20000); present(i&1);}
    g_cut = 1; for (int i=0;i<40;i++){usleep(10000); present(i&1);}
    present(0); present(1);
    { const Ctrl *l = ctrls_for(0); float ca=centre_x_at(&l[BA],s_aspect,0,BA,s_layout_custom[0][BA]), cs=centre_x_at(&l[START],s_aspect,0,START,s_layout_custom[0][START]);
      int ha = hit(ca,l[BA].y,false), hs = hit(cs,l[START].y,false);
      printf("cutscene: s_cut=%d, mismatches=%d, tap on A -> %d (want -1), tap on START -> %d (want %d)\n", s_cut, compare_reference(), ha, hs, START); }
    g_cut = 0; for (int i=0;i<40;i++){usleep(10000); present(i&1);} present(0); present(1);
    printf("after cutscene: s_cut=%d, mismatches=%d\n", s_cut, compare_reference());
#endif
    return 0;
}
