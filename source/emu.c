#include "emu.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "crash.h"
#include "frameinterp.h"
#include "gfx.h"
#include "input.h"
#include "keybind.h"
#include "keymap.h"
#include "lang.h"
#include "manifest.h"
#include "midp/midp.h"
#include "platform.h"
#include "settings.h"
#include "vkb.h"
#include "vpad.h"
#include "vm/vm.h"
#include "vm/zip.h"

// Thư viện CLDC/MIDP đã biên dịch, nhúng lúc build (classlib_data.c)
extern const unsigned char classlib_jar[];
extern const size_t classlib_jar_size;

// Mỗi lượt VM chạy tối đa bấy nhiêu ms rồi mới kiểm tra cờ dừng / ngủ
#define VM_SLICE_MS      8
#define REPEAT_DELAY_MS  400
#define REPEAT_RATE_MS   100
#define EXIT_CONFIRM_MS  2000

// Nút thoát cho màn cảm ứng, chỉ có khi không có tay cầm (không bấm được nút -)
#define TOUCH_EXIT_SIZE  56
#define TOUCH_EXIT_X     (SCREEN_W - TOUCH_EXIT_SIZE - 12)
#define TOUCH_EXIT_Y     12

static bool running;
static ZipFile *syslib, *game;
static Manifest manifest;
static char game_name[128];
static char rms_dir[512];
static char files_dir[512];
static char exit_msg[256];
static bool exit_oom;               // thoát vì hết RAM
static FILE *log_file;

static int screen_img;
// Sharp-bilinear: phóng nguyên lần (giữ điểm ảnh) vào ảnh trung gian rồi thu mịn xuống màn hình
static int sharp_img;
static bool sharp_dirty;
// Chữ mịn nét cao: khung hình gấp hires_k lần (chỉ khi game có chữ vẽ bằng font hệ thống)
static int hires_img;
static int hires_k;
static bool show_hires;
// Nội suy khung hình thử nghiệm (frameinterp.h)
static bool interp_on;
// Đo hiệu năng. Cài đặt -> Hiện FPS: hiện ở góc màn hình, bật thêm Ghi log thì ghi ra <data>/log.txt
// (desktop: J2ME_NX_PROF=1 ghi ra stderr)
static double stat_vm_max, stat_vm_sum;
static Uint64 stat_last_frame;

// ---------------------------------------------------------------------------
// Luồng VM: chạy code Java song song với luồng chính (nhận phím, vẽ, chờ vsync).
// Luồng chính không chờ VM: phím đi qua hàng đợi, màn hình qua framebuffer (khoá riêng
// trong midp.c). vm_lock chỉ dùng khi dừng game và mở bàn phím ảo: luồng chính tăng
// main_waiting, VM dừng sau lượt thread hiện tại và nhường.
static SDL_mutex *vm_lock;
static SDL_cond *vm_wake;          // báo luồng VM: có sự kiện mới / phải dừng
static SDL_cond *kb_cond;          // bàn phím ảo: yêu cầu / đã xong
static PlatformThread *vm_thread;
static bool cpu_boosted;      // đã bật tăng xung cho phiên này (trả lại khi dừng VM)
static volatile int main_waiting;
static volatile bool vm_stop_req;
static volatile bool vm_dead;
// Thống kê do luồng VM tính mỗi giây
static volatile int pub_cpu;
static volatile double pub_vm_max;

// ---------------------------------------------------------------------------
// Log khựng (ghi vào log.txt khi bật Cài đặt -> Ghi log): khựng thi thoảng trên Switch khó bắt bằng log hiệu năng.
// - luồng VM: 1 lượt chạy quá STALL_MS (kèm GC), game ngừng vẽ giữa lúc đang hoạt hình (kèm trạng thái thread)
// - luồng chính: 1 khung hình quá STALL_MS, chia theo phần (phím, chờ khoá, vẽ, giao diện + chờ vsync)
// - luồng canh: đang kẹt quá STALL_WATCH_MS thì ghi chỗ đang kẹt (native nào, GC, phần nào của luồng chính)
#define STALL_MS 200
#define STALL_WATCH_MS 400
#define STALL_MAX_LINES 500
enum { PH_UI, PH_UPDATE, PH_FB_WAIT, PH_DRAW, PH_COUNT };
static const char *const PHASE_NAMES[] = { "giao dien / cho vsync", "xu ly phim", "cho khoa khung hinh", "ve" };
static SDL_mutex *stall_lock;
static int stall_lines;
static Uint64 stall_t0;
static PlatformThread *watch_thread;
static volatile bool watch_stop;
static volatile Uint64 vm_slice_at;    // lúc bắt đầu lượt VM đang chạy (0 = không chạy)
static volatile Uint64 main_beat;      // lúc luồng chính vẽ xong khung hình gần nhất
static volatile int main_phase;
static double ph_ms[PH_COUNT];                // thời gian từng phần của khung hình đang vẽ (luồng chính)
static Uint64 ph_at;

static double ticks_ms(Uint64 a, Uint64 b) {
    return (double)(b - a) * 1000.0 / (double)SDL_GetPerformanceFrequency();
}

static void stall_log(const char *fmt, ...) {
    char buf[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    vm_prof_log("KHUNG %s", buf);
    SDL_LockMutex(stall_lock);
    if (log_file && stall_lines < STALL_MAX_LINES) {
        double t = ticks_ms(stall_t0, SDL_GetPerformanceCounter()) / 1000.0;
        fprintf(log_file, "[khung %.3fs] %s\n", t, buf);
        if (++stall_lines == STALL_MAX_LINES)
            fprintf(log_file, "[khung] du %d dong, ngung ghi\n", STALL_MAX_LINES);
        fflush(log_file);
    }
    SDL_UnlockMutex(stall_lock);
}

static void stall_line(const char *line) {
    stall_log("  %s", line);
}

// Luồng chính chuyển sang phần khác: cộng thời gian phần vừa xong
static void phase(int ph) {
    Uint64 now = SDL_GetPerformanceCounter();
    if (ph_at)
        ph_ms[main_phase] += ticks_ms(ph_at, now);
    ph_at = now;
    main_phase = ph;
}

static int watch_main(void *arg) {
    (void)arg;
    Uint64 told_slice = 0, told_beat = 0;
    while (!watch_stop) {
        SDL_Delay(50);
        Uint64 now = SDL_GetPerformanceCounter();
        Uint64 s = vm_slice_at;
        if (s && s != told_slice && ticks_ms(s, now) > STALL_WATCH_MS) {
            told_slice = s;
            Method *m = vm_native_now;
            if (vm_gc_running)
                stall_log("VM dang ket %.0f ms: GC", ticks_ms(s, now));
            else if (m)
                stall_log("VM dang ket %.0f ms: native %s.%s", ticks_ms(s, now), m->owner->name, m->name);
            else
                stall_log("VM dang ket %.0f ms: bytecode", ticks_ms(s, now));
        }
        Uint64 b = main_beat;
        if (b && b != told_beat && ticks_ms(b, now) > STALL_WATCH_MS) {
            told_beat = b;
            stall_log("luong chinh dang ket %.0f ms: %s", ticks_ms(b, now), PHASE_NAMES[main_phase]);
        }
    }
    return 0;
}

// Game vẫn đẩy khung hình (FPS đủ) mà nội dung đứng yên, trong khi trước đó đang chuyển động
static void stall_check_static(jlong lf, uint32_t hash, bool new_frame) {
    static uint32_t last_hash;
    static jlong changed_at, change_gap = 1000000;
    static int same;
    static bool told;
    if (!lf) {
        changed_at = 0;
        change_gap = 1000000;
        told = false;
        return;
    }
    if (!new_frame)
        return;
    if (hash != last_hash) {
        if (told)
            stall_log("hinh dung %lld ms roi doi lai (game van ve %d khung)", (long long)(lf - changed_at), same);
        change_gap = changed_at ? lf - changed_at : 1000000;
        last_hash = hash;
        changed_at = lf;
        same = 0;
        told = false;
    } else if (++same >= 10 && !told && change_gap < 200 && lf - changed_at > 1000) {
        told = true;
        stall_log("hinh dung %lld ms du game van ve %d khung, thread:", (long long)(lf - changed_at), same);
        vm_dump_threads(stall_line);
    }
}

// Luồng VM, sau mỗi lượt
static void stall_check_vm(double slice_ms) {
    static jlong seen, gap_prev = 1000000;
    static bool told;
    double gc = vm_take_gc_ms();
    if (slice_ms > STALL_MS) {
        stall_log("VM chay lien %.0f ms (GC %.0f ms), thread:", slice_ms, gc);
        vm_dump_threads(stall_line);
    }
    // Game đang hoạt hình (2 khung hình trước cách nhau < 150ms) mà ngừng vẽ
    uint32_t hash;
    jlong lf = midp_last_flush_ms(&hash), now = vm_time_ms();
    stall_check_static(lf, hash, lf != seen);
    if (!lf) {
        seen = 0;
        gap_prev = 1000000;
        told = false;
    } else if (lf != seen) {
        if (seen && gap_prev < 150 && lf - seen > STALL_MS)
            stall_log("game khong ve %lld ms", (long long)(lf - seen));
        gap_prev = seen ? lf - seen : 1000000;
        seen = lf;
        told = false;
    } else if (!told && gap_prev < 150 && now - lf > 500) {
        told = true;
        stall_log("game chua ve %lld ms, thread:", (long long)(now - lf));
        vm_dump_threads(stall_line);
    }
}

static void stall_start(void) {
    if (!stall_lock)
        stall_lock = SDL_CreateMutex();
    stall_lines = 0;
    stall_t0 = SDL_GetPerformanceCounter();
    vm_slice_at = 0;
    main_beat = 0;
    main_phase = PH_UI;
    memset(ph_ms, 0, sizeof(ph_ms));
    ph_at = 0;
    vm_take_gc_ms();
    watch_stop = false;
    watch_thread = platform_thread_start(watch_main, NULL);
}

static void stall_stop(void) {
    if (!watch_thread)
        return;
    watch_stop = true;
    platform_thread_join(watch_thread);
    watch_thread = NULL;
}

static struct {
    bool pending, done;
    const char *title, *text;
    int max_len, type;
    char *result;
} kb;

static void lock_vm(void) {
    if (!vm_thread) {
        return;
    }
    __atomic_add_fetch(&main_waiting, 1, __ATOMIC_SEQ_CST);
    SDL_LockMutex(vm_lock);
    __atomic_sub_fetch(&main_waiting, 1, __ATOMIC_SEQ_CST);
}

static void unlock_vm(void) {
    if (!vm_thread)
        return;
    SDL_CondSignal(vm_wake);
    SDL_UnlockMutex(vm_lock);
}

static int vm_thread_main(void *arg) {
    (void)arg;
    SDL_LockMutex(vm_lock);
    jlong stat_start = vm_time_ms();
    while (!vm_stop_req) {
        midp_poll_events();
        midp_audio_poll();
        Uint64 t0 = SDL_GetPerformanceCounter();
        vm_slice_at = t0;
        VMRunResult r = vm_run_slice(VM_SLICE_MS);
        vm_slice_at = 0;
        double ms = (SDL_GetPerformanceCounter() - t0) * 1000.0 / SDL_GetPerformanceFrequency();
        stall_check_vm(ms);
        stat_vm_sum += ms;
        if (ms > stat_vm_max)
            stat_vm_max = ms;
        if (ms > 30)
            vm_prof_log("vm slice %.1f ms", ms);
        if (r == VM_RUN_DEAD) {
            vm_dead = true;
            break;
        }
        jlong now = vm_time_ms();
        if (now - stat_start >= 1000) {
            pub_cpu = (int)(stat_vm_sum * 100.0 / (double)(now - stat_start));
            pub_vm_max = stat_vm_max;
            stat_vm_sum = 0;
            stat_vm_max = 0;
            stat_start = now;
        }
        if (r == VM_RUN_IDLE) {
            // Ngủ tới khi thread Java thức dậy; phím mới thì luồng chính báo vm_wake
            // (có thể lỡ tín hiệu nên chờ tối đa 4ms)
            jlong next = vm_next_wakeup();
            jlong wait = next < 0 ? 4 : next - now;
            if (wait > 4)
                wait = 4;
            if (wait > 0 && !main_waiting)
                SDL_CondWaitTimeout(vm_wake, vm_lock, (Uint32)wait);
        }
        // Nhường khoá cho luồng chính (CondWait nhả khoá, unlock_vm báo lại)
        while (main_waiting && !vm_stop_req)
            SDL_CondWaitTimeout(vm_wake, vm_lock, 1);
    }
    SDL_UnlockMutex(vm_lock);
    return 0;
}

// Bàn phím ảo phải mở trên luồng chính: luồng VM gửi yêu cầu rồi chờ (CondWait nhả vm_lock)
static char *vm_keyboard(const char *title, const char *text, int max_len, int type) {
    if (!vm_thread)
        return platform_keyboard(title, text, max_len, type);
    kb.title = title;
    kb.text = text;
    kb.max_len = max_len;
    kb.type = type;
    kb.result = NULL;
    kb.done = false;
    kb.pending = true;
    while (!kb.done && !vm_stop_req)
        SDL_CondWait(kb_cond, vm_lock);
    kb.pending = false;
    return kb.result;
}

// Luồng chính, đang giữ vm_lock
static void serve_keyboard(void) {
    if (!kb.pending || kb.done)
        return;
    kb.result = platform_keyboard(kb.title, kb.text, kb.max_len, kb.type);
    kb.done = true;
    SDL_CondSignal(kb_cond);
}

static void vm_thread_stop(void) {
    if (!vm_thread)
        return;
    lock_vm();
    vm_stop_req = true;
    SDL_CondSignal(kb_cond);
    unlock_vm();
    platform_thread_join(vm_thread);
    if (cpu_boosted)
        platform_cpu_boost(false);
    cpu_boosted = false;
    vm_thread = NULL;
    vm_set_preempt_flag(NULL);
}

// ---------------------------------------------------------------------------
// MIDlet.platformRequest: trang web mở bằng trình duyệt. Luồng VM chỉ ghi yêu cầu, luồng chính mở.

static SDL_mutex *req_lock;
static char *req_url;                   // yêu cầu chờ xử lý (malloc)
static char toast[256];
static Uint32 toast_until;

static void show_toast(const char *msg, Uint32 ms) {
    snprintf(toast, sizeof(toast), "%s", msg);
    toast_until = SDL_GetTicks() + ms;
}

static void host_platform_request(const char *url) {
    SDL_LockMutex(req_lock);
    free(req_url);
    req_url = url[0] ? strdup(url) : NULL;
    SDL_UnlockMutex(req_lock);
}

static void release_all_keys(void);

// Luồng chính, mỗi frame. Trình duyệt chỉ mở trang web (Java đã chặn link khác)
static void link_update(void) {
    SDL_LockMutex(req_lock);
    char *u = req_url;
    req_url = NULL;
    SDL_UnlockMutex(req_lock);
    if (!u)
        return;
    // Trình duyệt chặn tới khi đóng: nhả phím đang giữ trước
    release_all_keys();
    OpenUrlResult r = strstr(u, "://") ? platform_open_url(u) : OPEN_URL_FAILED;
    free(u);
    if (r == OPEN_URL_NEED_APP)
        show_toast(tr(S_BROWSER_NEEDS_APP), 6000);
    else if (r == OPEN_URL_FAILED)
        show_toast(tr(S_LINK_FAILED), 3000);
}

// Dừng hẳn (thoát game)
static void link_stop(void) {
    if (req_lock) {
        SDL_LockMutex(req_lock);
        free(req_url);
        req_url = NULL;
        SDL_UnlockMutex(req_lock);
    }
    toast_until = 0;
}

// Gọi sau khi đã mở log_file
static void prof_start(void) {
    FILE *f = SDL_getenv("J2ME_NX_PROF") ? stderr : settings()->show_fps ? log_file : NULL;
    vm_prof_open(f);
}

static void prof_stop(void) {
    vm_prof_flush();
    vm_prof_open(NULL);
}
static int scr_w, scr_h;
static int fps_limit;
static const KeyMap *keymap;
static int binds[BIND_COUNT];      // nút Switch -> phím điện thoại của ứng dụng đang chạy
static SDL_Rect dst;

// Phím J2ME đang giữ (đếm số nguồn: tay cầm + bàn phím)
#define KEY_INDEX(code) ((code) + 16)
#define KEY_SLOTS 80
static int key_held[KEY_SLOTS];
static Uint32 key_repeat_at[KEY_SLOTS];
static Uint32 exit_confirm_until;
static bool exit_now;
static bool pointer_down;

// ---------------------------------------------------------------------------
// Host callback cho VM / MIDP

static uint8_t *host_read_file(const char *name, size_t *size, bool *from_game) {
    uint8_t *d = zip_read(syslib, name, size);
    if (d) {
        *from_game = false;
        return d;
    }
    d = zip_read(game, name, size);
    *from_game = d != NULL;
    return d;
}

static uint8_t *host_read_resource(const char *name, size_t *size) {
    return zip_read(game, name, size);
}

static void host_log(const char *msg) {
    crash_log(msg);
    if (log_file) {
        fprintf(log_file, "%s\n", msg);
        fflush(log_file);
    }
}

// ---------------------------------------------------------------------------
// Báo cáo crash (crash.c)

static bool crash_reported;     // lần chơi này đã ghi báo cáo

// Game Java có exception không ai bắt: ghi 1 báo cáo cho lần chơi này
static bool report_java_crash(char *name, size_t size) {
    if (crash_reported || !vm_last_uncaught()[0])
        return false;
    crash_reported = true;
    return crash_write_report("Game Java bi loi (exception khong ai bat)", vm_last_uncaught(), name, size);
}

// Không chạy được game: ghi báo cáo, thêm tên file vào thông báo lỗi
static void report_start_error(const char *title, char *err, size_t err_size) {
    char detail[4096 + 300], name[64];
    snprintf(detail, sizeof(detail), "%s\n\n%s", vm_last_error(), vm_last_uncaught());
    crash_reported = true;
    if (crash_write_report(title, detail, name, sizeof(name))) {
        size_t n = strlen(err);
        snprintf(err + n, err_size - n, " (crash/%s)", name);
    }
}

static void host_exit(int status) {
    (void)status;
    exit_now = true;
}

static const char *host_app_property(const char *key) {
    return manifest_get(&manifest, key);
}

// ---------------------------------------------------------------------------

static void base_name(const char *path, char *out, size_t size) {
    const char *s = strrchr(path, '/');
    s = s ? s + 1 : path;
    snprintf(out, size, "%s", s);
    char *dot = strrchr(out, '.');
    if (dot && strcasecmp(dot, ".jar") == 0)
        *dot = '\0';
}

// Ưu tiên: tuỳ chọn riêng của game > khai báo trong MANIFEST/JAD > cài đặt chung
static void parse_screen_size(const GameSettings *gs) {
    if (gs->screen_w) {
        scr_w = gs->screen_w;
        scr_h = gs->screen_h;
        return;
    }
    scr_w = settings()->screen_w;
    scr_h = settings()->screen_h;
    const char *v = manifest_get(&manifest, "Nokia-MIDlet-Original-Display-Size");
    if (!v)
        v = manifest_get(&manifest, "J2ME-NX-Screen-Size");
    int w, h;
    if (v && sscanf(v, "%d%*[ ,xX]%d", &w, &h) == 2 && settings_valid_screen(w, h)) {
        scr_w = w;
        scr_h = h;
    }
}

static void key_change(int code, bool down);
static void vkb_send(int type, int code);

static void compute_dst(void) {
    float s = (float)SCREEN_W / scr_w;
    if ((float)SCREEN_H / scr_h < s)
        s = (float)SCREEN_H / scr_h;
    // Phóng số nguyên: điểm ảnh đều nhau (nhỏ hơn màn hình thì giữ 1x... trừ khi không vừa)
    if (settings()->scale_mode == 2 && s >= 1.0f)
        s = (float)(int)s;
    dst.w = (int)(scr_w * s);
    dst.h = (int)(scr_h * s);
    dst.x = (SCREEN_W - dst.w) / 2;
    dst.y = (SCREEN_H - dst.h) / 2;
}

bool emu_start(const char *jar_path, const char *game_id, int midlet, char *err, size_t err_size) {
    emu_stop();
    exit_msg[0] = '\0';
    exit_oom = false;
    exit_now = false;
    exit_confirm_until = 0;
    memset(key_held, 0, sizeof(key_held));
    pointer_down = false;

    syslib = zip_open_mem(classlib_jar, classlib_jar_size, false);
    game = zip_open_file(jar_path);
    if (!syslib || !game) {
        snprintf(err, err_size, "%s", tr(!syslib ? S_ERR_SYSLIB : S_ERR_OPEN_JAR));
        emu_stop();
        return false;
    }

    // Thuộc tính: JAD (nếu có, cạnh file JAR) ưu tiên hơn MANIFEST.MF
    manifest_load(&manifest, jar_path, game);

    char cls[256];
    if (midlet < 1)
        midlet = 1;
    if (!manifest_midlet_entry(&manifest, midlet, 2, cls, sizeof(cls))) {
        snprintf(err, err_size, "%s", tr(S_ERR_NO_MIDLET));
        emu_stop();
        return false;
    }

    base_name(jar_path, game_name, sizeof(game_name));
    const char *name = manifest_get(&manifest, "MIDlet-Name");
    if (name)
        snprintf(game_name, sizeof(game_name), "%s", name);

    char base[256];
    if (game_id)
        snprintf(base, sizeof(base), "%s", game_id);
    else
        base_name(jar_path, base, sizeof(base));
    snprintf(rms_dir, sizeof(rms_dir), "%s/rms/%s", platform_data_dir(), base);
    snprintf(files_dir, sizeof(files_dir), "%s/files/%s", platform_data_dir(), base);

    mkdir(platform_data_dir(), 0777);
    char log_path[600];
    snprintf(log_path, sizeof(log_path), "%s/log.txt", platform_data_dir());
    // Cài đặt -> Ghi log: tắt thì không ghi gì xuống thẻ SD (game in exception liên tục làm đơ trên Switch)
    if (settings()->write_log) {
        // Giữ log lần chơi trước (khựng / lỗi thường chỉ để ý sau khi đã mở lại game)
        char prev_path[600];
        snprintf(prev_path, sizeof(prev_path), "%s/log-prev.txt", platform_data_dir());
        remove(prev_path);
        rename(log_path, prev_path);
        log_file = fopen(log_path, "w");
    }
    if (log_file)
        fprintf(log_file, "J2ME-NXX v" APP_VERSION_STR " - %s (%s)\n", jar_path, cls);
    crash_set_game(jar_path, cls);
    crash_reported = false;
    prof_start();

    GameSettings gs;
    game_settings_load(base, &gs);
    fps_limit = gs.fps_limit >= 0 ? gs.fps_limit : settings()->fps_limit;
    int km = gs.keymap >= 0 ? gs.keymap : settings()->keymap;
    // Game Motorola MIDP 1.0 (có thuộc tính Mot-*) dùng mã phím dương của máy Motorola cũ
    const char *profile = manifest_get(&manifest, "MicroEdition-Profile");
    if (gs.keymap < 0 && km == KEYMAP_NOKIA && profile && strstr(profile, "MIDP-1") &&
        (manifest_get(&manifest, "Mot-Program-Space-Requirement") || manifest_get(&manifest, "Mot-Data-Space-Requirement")))
        km = KEYMAP_MOTOROLA_OLD;
    keymap = keymap_get(km);
    for (int b = 0; b < BIND_COUNT; b++)
        binds[b] = gs.keybinds[b] != BIND_INHERIT ? gs.keybinds[b] : settings()->keybinds[b];
    parse_screen_size(&gs);
    compute_dst();

    VMHost host = {
        .read_file = host_read_file,
        .read_resource = host_read_resource,
        .log = host_log,
        .exit_request = host_exit,
        // J2ME_NX_AOT: bật để thử trên desktop không cần vào Cài đặt
        .aot = (gs.aot >= 0 ? gs.aot == 1 : settings()->aot) || SDL_getenv("J2ME_NX_AOT") != NULL,
        .print_traces = log_file != NULL,   // Cài đặt -> Ghi log
    };
    midp_register_natives();
    if (!vm_init(&host)) {
        snprintf(err, err_size, tr(S_ERR_VM), vm_last_error());
        report_start_error("Khong khoi dong duoc may ao Java", err, err_size);
        emu_stop();
        return false;
    }
    char sf2[600];
    SoundFontChoice sf = settings_soundfont(sf2, sizeof(sf2));
    midp_audio_set_soundfont(sf == SOUNDFONT_FILE ? sf2 : sf == SOUNDFONT_BUILTIN ? MIDP_SOUNDFONT_BUILTIN : NULL);
    vkb_start(settings()->vkb_bubble, vkb_send);
    // Phím ảo: cần điều khiển đi theo ánh xạ của stick trái
    int dirs[4] = { binds[BIND_UP], binds[BIND_DOWN], binds[BIND_LEFT], binds[BIND_RIGHT] };
    vpad_start(gs.vpad >= 0 ? gs.vpad == 1 : settings()->vpad, &settings()->vpad_layout, dirs, key_change);

    // Font hệ thống: tự khử răng cưa và vẽ ở cỡ gần độ phân giải màn hình (hệ số nguyên nhỏ nhất >= tỉ lệ
    // phóng). Chữ mịn thường chỉ khử răng cưa ở độ phân giải của game.
    bool system_font = gs.system_font >= 0 ? gs.system_font != 0 : settings()->system_font;
    bool smooth_text = system_font || (gs.smooth_text >= 0 ? gs.smooth_text != 0 : settings()->smooth_text);
    hires_k = system_font ? (dst.h + scr_h - 1) / scr_h : 0;
    if (hires_k > 4)
        hires_k = 4;
    if (hires_k < 2)
        hires_k = 0;
    show_hires = false;
    // J2ME_NX_INTERP: bật để thử trên desktop không cần vào Cài đặt
    interp_on = ((gs.frame_interp >= 0 ? gs.frame_interp == 1 : settings()->frame_interp) ||
                 SDL_getenv("J2ME_NX_INTERP") != NULL);

    MidpConfig mc = {
        .screen_w = scr_w,
        .screen_h = scr_h,
        .rms_dir = rms_dir,
        .files_dir = files_dir,
        .app_property = host_app_property,
        .keyboard = vm_keyboard,
        .platform_request = host_platform_request,
        .vibrate = NULL,
        .fps_limit = fps_limit,
        .smooth_text = smooth_text,
        .text_hires = hires_k,
        .system_font = system_font,
        .font_scale = gs.font_scale > 0 ? gs.font_scale : settings()->font_scale,
        .lang = lang_code(lang_get()),
        .platform = keymap->platform,
        .keycodes = { keymap->up, keymap->down, keymap->left, keymap->right, keymap->fire, keymap->soft_left,
                      keymap->soft_right, keymap->clear },
    };
    if (!midp_start(&mc, cls)) {
        snprintf(err, err_size, tr(S_ERR_MIDLET), vm_last_error());
        report_start_error("Khong chay duoc MIDlet", err, err_size);
        emu_stop();
        return false;
    }

    screen_img = gfx_image_create(scr_w, scr_h, false);
    // Hệ số nguyên nhỏ nhất >= tỉ lệ phóng; tỉ lệ đã là số nguyên thì không cần ảnh trung gian
    int k = (dst.h + scr_h - 1) / scr_h;
    if (settings()->scale_mode == 0 && dst.h % scr_h != 0 && k >= 2) {
        if (k > 4)
            k = 4;
        sharp_img = gfx_image_create(scr_w * k, scr_h * k, true);
        sharp_dirty = true;
    }
    if (hires_k)
        hires_img = gfx_image_create(scr_w * hires_k, scr_h * hires_k, true);
    stat_vm_max = 0;
    stat_vm_sum = 0;
    stat_last_frame = 0;
    vm_prof_log("screen %dx%d  scale %d  fps_limit %d", scr_w, scr_h, settings()->scale_mode, fps_limit);

    if (!vm_lock) {
        vm_lock = SDL_CreateMutex();
        vm_wake = SDL_CreateCond();
        req_lock = SDL_CreateMutex();
        kb_cond = SDL_CreateCond();
    }
    vm_stop_req = false;
    vm_dead = false;
    main_waiting = 0;
    memset(&kb, 0, sizeof(kb));
    vm_set_preempt_flag(&main_waiting);
    if (log_file)
        fprintf(log_file, "man %dx%d  fps %d  aot %d  scale %d  chu net cao %d  soundfont %d  noi suy %d\n", scr_w,
                scr_h, fps_limit, host.aot, settings()->scale_mode, hires_k, (int)sf, interp_on);
    stall_start();
    cpu_boosted = settings()->cpu_boost;
    if (cpu_boosted)
        platform_cpu_boost(true);
    vm_thread = platform_thread_start(vm_thread_main, NULL);
    if (!vm_thread) {
        vm_set_preempt_flag(NULL);
        snprintf(err, err_size, tr(S_ERR_VM), "thread");
        emu_stop();
        return false;
    }
    running = true;
    return true;
}

void emu_stop(void) {
    vm_thread_stop();
    stall_stop();
    link_stop();
    if (running) {
        char name[64];
        report_java_crash(name, sizeof(name));
    }
    if (running || syslib || game) {
        vm_shutdown();
        midp_shutdown();
    }
    running = false;
    prof_stop();
    gfx_image_free(screen_img);
    gfx_image_free(sharp_img);
    gfx_image_free(hires_img);
    screen_img = sharp_img = hires_img = 0;
    frameinterp_reset();
    interp_on = false;
    zip_close(syslib);
    zip_close(game);
    syslib = game = NULL;
    manifest_free(&manifest);
    if (log_file)
        fclose(log_file);
    log_file = NULL;
    crash_set_game(NULL, NULL);
    // Game đã giải phóng bộ nhớ: lấy lại RAM dự phòng (nếu đã nhả vì hết RAM)
    crash_restore_reserve();
}

bool emu_running(void) {
    return running;
}

const char *emu_exit_message(void) {
    return exit_msg;
}

bool emu_exit_out_of_memory(void) {
    return exit_oom;
}

// ---------------------------------------------------------------------------
// Phím

#ifndef __SWITCH__
static void record_key(int code, bool down);
#endif

static void key_change(int code, bool down) {
    if (!code)
        return;
    int i = KEY_INDEX(code);
    if (i < 0 || i >= KEY_SLOTS)
        return;
    if (down) {
        if (key_held[i]++ == 0) {
            midp_post_key(keymap_translate(keymap, code), true);
            key_repeat_at[i] = SDL_GetTicks() + REPEAT_DELAY_MS;
#ifndef __SWITCH__
            record_key(code, true);
#endif
        }
    } else if (key_held[i] > 0 && --key_held[i] == 0) {
        midp_post_key(keymap_translate(keymap, code), false);
#ifndef __SWITCH__
        record_key(code, false);
#endif
    }
}

// Phím từ bàn phím ảo QWERTY (chữ, số, ký hiệu gửi đúng mã ký tự như máy có bàn phím QWERTY)
static void vkb_send(int type, int code) {
    code = keymap_translate(keymap, code);
    if (type == MIDP_EV_KEY_REPEATED)
        midp_post_event_async(type, code, 0);
    else
        midp_post_key(code, type == MIDP_EV_KEY_PRESSED);
}

// Nhả mọi phím đang giữ (trước khi mở trình duyệt)
static void release_all_keys(void) {
    vkb_release_all();
    vpad_release_all();
    for (int i = 0; i < KEY_SLOTS; i++) {
        if (key_held[i]) {
            midp_post_key(keymap_translate(keymap, i - 16), false);
            key_held[i] = 0;
        }
    }
}

static void update_repeat(void) {
    Uint32 now = SDL_GetTicks();
    for (int i = 0; i < KEY_SLOTS; i++) {
        if (key_held[i] && SDL_TICKS_PASSED(now, key_repeat_at[i])) {
            midp_post_event_async(MIDP_EV_KEY_REPEATED, keymap_translate(keymap, i - 16), 0);
            key_repeat_at[i] = now + REPEAT_RATE_MS;
        }
    }
}

// Nút joystick của SDL2 bản Switch -> phím J2ME theo bảng ánh xạ
static int joy_to_key(int button) {
    int b = keybind_from_joy(button);
    return b >= 0 ? binds[b] : 0;
}

// Bàn phím desktop: các phím đóng vai nút Switch (giống input.c) đi qua bảng ánh xạ
static int keyboard_to_bind(SDL_Keycode k) {
    switch (k) {
    case SDLK_UP:        return BIND_UP;
    case SDLK_DOWN:      return BIND_DOWN;
    case SDLK_LEFT:      return BIND_LEFT;
    case SDLK_RIGHT:     return BIND_RIGHT;
    case SDLK_RETURN:    return BIND_A;
    case SDLK_BACKSPACE: return BIND_B;
    case SDLK_s:         return BIND_X;
    case SDLK_a:         return BIND_Y;
    case SDLK_q:         return BIND_L;
    case SDLK_w:         return BIND_R;
    default:             return -1;
    }
}

static int keyboard_to_key(SDL_Keycode k) {
    int b = keyboard_to_bind(k);
    if (b >= 0)
        return binds[b];
    switch (k) {
    case SDLK_SPACE:    return MIDP_KEY_FIRE;
    case SDLK_F1:       return MIDP_KEY_SOFT_LEFT;
    case SDLK_F2:       return MIDP_KEY_SOFT_RIGHT;
    case SDLK_KP_MULTIPLY: return MIDP_KEY_STAR;
    case SDLK_KP_DIVIDE:   return MIDP_KEY_POUND;
    case SDLK_KP_0:     return '0';
    case SDLK_KP_1:     return '1';
    case SDLK_KP_2:     return '2';
    case SDLK_KP_3:     return '3';
    case SDLK_KP_4:     return '4';
    case SDLK_KP_5:     return '5';
    case SDLK_KP_6:     return '6';
    case SDLK_KP_7:     return '7';
    case SDLK_KP_8:     return '8';
    case SDLK_KP_9:     return '9';
    default:
        if (k >= SDLK_0 && k <= SDLK_9)
            return '0' + (k - SDLK_0);
        return 0;
    }
}

static void request_exit(void) {
    Uint32 now = SDL_GetTicks();
    if (exit_confirm_until && !SDL_TICKS_PASSED(now, exit_confirm_until))
        exit_now = true;
    else
        exit_confirm_until = now + EXIT_CONFIRM_MS;
}

static bool touch_exit(VkbPointer type, int x, int y) {
    if (type != VKB_DOWN || input_has_controller())
        return false;
    if (x < TOUCH_EXIT_X || x >= TOUCH_EXIT_X + TOUCH_EXIT_SIZE || y < TOUCH_EXIT_Y || y >= TOUCH_EXIT_Y + TOUCH_EXIT_SIZE)
        return false;
    request_exit();
    return true;
}

static bool to_screen(int lx, int ly, int *sx, int *sy) {
    *sx = (lx - dst.x) * scr_w / dst.w;
    *sy = (ly - dst.y) * scr_h / dst.h;
    return lx >= dst.x && ly >= dst.y && lx < dst.x + dst.w && ly < dst.y + dst.h;
}

static void pointer(int type, int lx, int ly) {
    int x, y;
    bool inside = to_screen(lx, ly, &x, &y);
    if (type == MIDP_EV_POINTER_PRESSED) {
        if (!inside)
            return;
        pointer_down = true;
    } else if (!pointer_down) {
        return;
    }
    if (!inside) {
        x = x < 0 ? 0 : x >= scr_w ? scr_w - 1 : x;
        y = y < 0 ? 0 : y >= scr_h ? scr_h - 1 : y;
    }
    if (type == MIDP_EV_POINTER_RELEASED)
        pointer_down = false;
    midp_post_event_async(type, x, y);
}

static void handle_event(const SDL_Event *e);

void emu_handle_event(const SDL_Event *e) {
    if (!running)
        return;
    handle_event(e);
    if (vm_wake)
        SDL_CondSignal(vm_wake);
}

static void handle_event(const SDL_Event *e) {
    switch (e->type) {
    case SDL_JOYBUTTONDOWN:
    case SDL_JOYBUTTONUP:
        if (e->jbutton.button == 11) {          // nút -: thoát game
            if (e->type == SDL_JOYBUTTONDOWN)
                request_exit();
            break;
        }
        key_change(joy_to_key(e->jbutton.button), e->type == SDL_JOYBUTTONDOWN);
        break;
    case SDL_KEYDOWN:
    case SDL_KEYUP:
        if (e->key.repeat)
            break;
        if (e->key.keysym.sym == SDLK_ESCAPE) {
            if (e->type == SDL_KEYDOWN)
                request_exit();
            break;
        }
        key_change(keyboard_to_key(e->key.keysym.sym), e->type == SDL_KEYDOWN);
        break;
    case SDL_FINGERDOWN:
    case SDL_FINGERUP:
    case SDL_FINGERMOTION: {
        int ww, wh, lx, ly;
        gfx_window_size(&ww, &wh);
        gfx_window_to_screen(e->tfinger.x * ww, e->tfinger.y * wh, &lx, &ly);
        VkbPointer pt = e->type == SDL_FINGERDOWN ? VKB_DOWN : e->type == SDL_FINGERUP ? VKB_UP : VKB_MOVE;
        if (vkb_pointer(e->tfinger.fingerId, pt, lx, ly) || touch_exit(pt, lx, ly)
            || vpad_pointer(e->tfinger.fingerId, pt, lx, ly))
            break;
        int type = e->type == SDL_FINGERDOWN ? MIDP_EV_POINTER_PRESSED
                 : e->type == SDL_FINGERUP ? MIDP_EV_POINTER_RELEASED : MIDP_EV_POINTER_DRAGGED;
        pointer(type, lx, ly);
        break;
    }
    case SDL_MOUSEBUTTONDOWN:
    case SDL_MOUSEBUTTONUP:
        if (e->button.which == SDL_TOUCH_MOUSEID || e->button.button != SDL_BUTTON_LEFT)
            break;
        VkbPointer pt = e->type == SDL_MOUSEBUTTONDOWN ? VKB_DOWN : VKB_UP;
        int mx, my;
        gfx_window_to_screen(e->button.x, e->button.y, &mx, &my);
        if (vkb_pointer(-1, pt, mx, my) || touch_exit(pt, mx, my) || vpad_pointer(-1, pt, mx, my))
            break;
        pointer(e->type == SDL_MOUSEBUTTONDOWN ? MIDP_EV_POINTER_PRESSED : MIDP_EV_POINTER_RELEASED, mx, my);
        break;
    case SDL_MOUSEMOTION: {
        if (e->motion.which == SDL_TOUCH_MOUSEID || !(e->motion.state & SDL_BUTTON_LMASK))
            break;
        int mx, my;
        gfx_window_to_screen(e->motion.x, e->motion.y, &mx, &my);
        if (!vkb_pointer(-1, VKB_MOVE, mx, my) && !vpad_pointer(-1, VKB_MOVE, mx, my))
            pointer(MIDP_EV_POINTER_DRAGGED, mx, my);
        break;
    }
    default:
        break;
    }
}

#ifndef __SWITCH__
// Kịch bản test tự động (chỉ bản desktop), theo mốc ms tính từ lúc game chạy:
//   J2ME_NX_KEYS="1500:-6,2000:-2:800"    bấm + nhả phím J2ME (mặc định giữ 120ms, số thứ 3 = ms giữ)
//   J2ME_NX_RECORD=/tmp/keys.txt          ghi phím người chơi bấm theo đúng định dạng J2ME_NX_KEYS
//   J2ME_NX_SHOTS="1000:/tmp/a.bmp,..."   chụp màn hình J2ME ra BMP
//   J2ME_NX_QUIT=5000                     thoát app
static Uint32 script_start;

static void record_key(int code, bool down) {
    static FILE *f;
    static Uint32 at[KEY_SLOTS];
    static bool first = true;
    const char *path = SDL_getenv("J2ME_NX_RECORD");
    if (!path || !script_start)
        return;
    if (!f && !(f = fopen(path, "w")))
        return;
    Uint32 t = SDL_GetTicks() - script_start;
    int i = KEY_INDEX(code);
    if (down) {
        at[i] = t;
        return;
    }
    fprintf(f, "%s%u:%d:%u", first ? "" : ",", at[i], code, t - at[i]);
    first = false;
    fflush(f);
}

static void script_step(void) {
    if (!script_start)
        script_start = SDL_GetTicks();
    Uint32 t = SDL_GetTicks() - script_start;
    static Uint32 last;
    const char *keys = SDL_getenv("J2ME_NX_KEYS");
    const char *shots = SDL_getenv("J2ME_NX_SHOTS");
    const char *quit = SDL_getenv("J2ME_NX_QUIT");
    for (const char *p = keys; p && *p;) {
        unsigned at, hold = 120;
        int code, n = 0;
        if (sscanf(p, "%u:%d%n", &at, &code, &n) != 2)
            break;
        p += n;
        // Mặc định giữ phím 120ms như bấm tay (nhiều game đọc trạng thái phím trong vòng lặp vẽ)
        if (*p == ':' && sscanf(p, ":%u%n", &hold, &n) == 1)
            p += n;
        if (at > last && at <= t)
            midp_post_key(keymap_translate(keymap, code), true);
        if (at + hold > last && at + hold <= t)
            midp_post_key(keymap_translate(keymap, code), false);
        if (*p == ',')
            p++;
    }
    for (const char *p = shots; p && *p;) {
        unsigned at;
        char path[256];
        int n = 0;
        if (sscanf(p, "%u:%255[^,]%n", &at, path, &n) != 2)
            break;
        if (at > last && at <= t) {
            int w, h;
            const uint32_t *fb = midp_framebuffer_lock(&w, &h, NULL);
            SDL_Surface *surf = SDL_CreateRGBSurfaceWithFormatFrom((void *)fb, w, h, 32, w * 4,
                                                                   SDL_PIXELFORMAT_ARGB8888);
            if (surf) {
                SDL_SaveBMP(surf, path);
                SDL_FreeSurface(surf);
            }
            midp_framebuffer_unlock();
        }
        p += n;
        if (*p == ',')
            p++;
    }
    // J2ME_NX_OOM=<ms>: giả lập hết RAM để thử màn hình báo lỗi
    const char *oom = SDL_getenv("J2ME_NX_OOM");
    if (oom && t >= (Uint32)atoi(oom))
        heap_set_out_of_memory();
    if (quit && t >= (Uint32)atoi(quit)) {
        SDL_Event e = { .type = SDL_QUIT };
        SDL_PushEvent(&e);
    }
    last = t;
}
#endif

bool emu_update(void) {
    if (!running)
        return false;
    phase(PH_UPDATE);
#ifndef __SWITCH__
    script_step();
#endif
    if (kb.pending && !kb.done) {
        lock_vm();
        serve_keyboard();
        unlock_vm();
    }
    link_update();
    update_repeat();
    vkb_update();
    // Hết RAM: thoát luôn (chạy tiếp thì chỗ cấp bộ nhớ khác cũng sẽ lỗi), giao diện báo cho người dùng
    if (heap_out_of_memory()) {
        crash_release_reserve();
        exit_oom = true;
        snprintf(exit_msg, sizeof(exit_msg), "%s", tr(S_OUT_OF_MEMORY));
        size_t used, total;
        platform_mem_usage(&used, &total);
        host_log("Het RAM, dong ung dung");
        vm_log("RAM %zu/%zuM, Java %zuK", used >> 20, total >> 20, heap_used() / 1024);
        phase(PH_UI);
        return false;
    }
    bool dead = vm_dead, quit = exit_now || midp_exit_requested();
    phase(PH_UI);
    if (!exit_now && !dead && !quit)
        return true;
    if (exit_now)
        exit_msg[0] = '\0';
    else if (dead)
        snprintf(exit_msg, sizeof(exit_msg), "%s", tr(S_GAME_ENDED));
    char name[64];
    if (report_java_crash(name, sizeof(name)))
        snprintf(exit_msg, sizeof(exit_msg), tr(S_GAME_CRASHED), name);
    return false;
}

// ---------------------------------------------------------------------------
// Vẽ

#define COL_BG    RGB(0x10, 0x11, 0x14)
#define COL_TEXT  RGB(0xee, 0xee, 0xee)
#define COL_DIM   RGB(0x8a, 0x8f, 0x98)
#define COL_WARN  RGB(0xff, 0xc1, 0x4d)

// Nhóm 4 hướng đang đúng mặc định thì gộp thành 1 dòng
static bool binds_default(BindButton from, BindButton to) {
    for (int b = from; b <= to; b++) {
        if (binds[b] != keybind_default(b))
            return false;
    }
    return true;
}

// Các dòng của bảng phím: nút (gộp các nút cùng phím) -> phím điện thoại
static int help_lines(char names[][96], const char **keys, int max) {
    int n = 0;
    bool done[BIND_COUNT] = { false };
    if (binds_default(BIND_UP, BIND_RIGHT)) {
        snprintf(names[n], 96, "D-pad / L-stick");
        keys[n++] = tr(S_HELP_DPAD);
        done[BIND_UP] = done[BIND_DOWN] = done[BIND_LEFT] = done[BIND_RIGHT] = true;
    }
    if (binds_default(BIND_RS_UP, BIND_RS_RIGHT)) {
        snprintf(names[n], 96, "R-stick");
        keys[n++] = "2 4 6 8";
        done[BIND_RS_UP] = done[BIND_RS_DOWN] = done[BIND_RS_LEFT] = done[BIND_RS_RIGHT] = true;
    }
    for (int b = 0; b < BIND_COUNT && n < max; b++) {
        if (done[b] || binds[b] == BIND_NONE)
            continue;
        names[n][0] = '\0';
        for (int o = b; o < BIND_COUNT; o++) {
            if (!done[o] && binds[o] == binds[b]) {
                size_t len = strlen(names[n]);
                snprintf(names[n] + len, 96 - len, "%s%s", len ? " / " : "", keybind_button_name(o));
                done[o] = true;
            }
        }
        keys[n++] = keybind_key_name(binds[b]);
    }
    if (n < max) {
        snprintf(names[n], 96, "%s", ICON_MINUS);
        keys[n++] = tr(S_HELP_EXIT);
    }
    return n;
}

static void draw_help(void) {
    char names[BIND_COUNT + 3][96];
    const char *keys[BIND_COUNT + 3];
    int count = help_lines(names, keys, BIND_COUNT + 3);
    int panel_w = dst.x;
    if (panel_w < 200)
        return;
    int x = 32, y = 40;
    gfx_text(FONT_LARGE, x, y, panel_w - 48, ALIGN_LEFT, COL_TEXT, game_name);
    y += gfx_font_height(FONT_LARGE) + 4;
    char info[96];
    if (fps_limit > 0)
        snprintf(info, sizeof(info), tr(S_SCREEN_INFO_FPS), scr_w, scr_h, fps_limit);
    else
        snprintf(info, sizeof(info), "%dx%d", scr_w, scr_h);
    gfx_text(FONT_SMALL, x, y, 0, ALIGN_LEFT, COL_DIM, info);
    y += 48;
    for (int i = 0; i < count && y < SCREEN_H - gfx_font_height(FONT_SMALL); i++) {
        // Tên nút dài (gộp nhiều nút) thì phím xuống dòng dưới
        int name_w = gfx_text(FONT_SMALL, x, y, panel_w - x - 16, ALIGN_LEFT, COL_TEXT, names[i]);
        if (name_w > 150)
            y += gfx_font_height(FONT_SMALL) + 2;
        gfx_text(FONT_SMALL, x + 160, y, panel_w - x - 170, ALIGN_LEFT, COL_DIM, keys[i]);
        y += gfx_font_height(FONT_SMALL) + 8;
    }
}

// Thống kê: số khung hình game vẽ ra trong 1 giây, % thời gian luồng VM chạy code Java
// shown: màn hình có ảnh mới (khung của game hoặc khung nội suy)
static void draw_stats(bool dirty, bool shown) {
    static Uint32 window_start;
    static int frames, shown_fps, shown_busy, out_frames, shown_out;
    static double shown_vm, frame_max;
    static int slow_frames, host_frames;

    if (dirty)
        frames++;
    if (shown)
        out_frames++;
    // Khoảng cách giữa 2 lần vẽ của app (gồm cả VM, vẽ, chờ vsync): lớn = khựng
    Uint64 pc = SDL_GetPerformanceCounter();
    if (stat_last_frame) {
        double gap = (pc - stat_last_frame) * 1000.0 / SDL_GetPerformanceFrequency();
        if (gap > frame_max)
            frame_max = gap;
        if (gap > 20)
            slow_frames++;
        host_frames++;
        if (gap > 50)
            vm_prof_log("frame gap %.1f ms", gap);
    }
    stat_last_frame = pc;
    Uint32 now = SDL_GetTicks();
    if (!window_start)
        window_start = now;
    Uint32 elapsed = now - window_start;
    if (elapsed >= 1000) {
        shown_fps = (int)(frames * 1000u / elapsed);
        shown_out = (int)(out_frames * 1000u / elapsed);
        shown_vm = pub_vm_max;
        shown_busy = pub_cpu;
        size_t ram_used, ram_total;
        platform_mem_usage(&ram_used, &ram_total);
        vm_prof_log("fps %d  hien %d  cpu %d%%  vm max %.1f ms  game gap max %d ms  frame max %.1f ms  slow %d/%d  "
                    "heap %zuK  ram %zu/%zuM",
                    shown_fps, shown_out, shown_busy, shown_vm, midp_take_frame_gap_max(), frame_max, slow_frames,
                    host_frames, heap_used() / 1024, ram_used >> 20, ram_total >> 20);
        vm_prof_flush();
        frame_max = 0;
        slow_frames = 0;
        host_frames = 0;
        frames = 0;
        out_frames = 0;
        window_start = now;
    }
    if (!settings()->show_fps)
        return;
    // Java: heap của VM; RAM: bộ nhớ cả app đang dùng / tối đa được cấp (Album ít hơn nhiều so với full RAM)
    size_t ram_used, ram_total;
    platform_mem_usage(&ram_used, &ram_total);
    char ram[48];
    if (ram_total)
        snprintf(ram, sizeof(ram), "%zu/%zuM", ram_used >> 20, ram_total >> 20);
    else
        snprintf(ram, sizeof(ram), "%zuM", ram_used >> 20);
    char buf[128], fps[32];
    // Nội suy: FPS của game -> số khung màn hình thực sự hiện
    if (interp_on)
        snprintf(fps, sizeof(fps), "%d \xE2\x86\x92 %d", shown_fps, shown_out);
    else
        snprintf(fps, sizeof(fps), "%d", shown_fps);
    snprintf(buf, sizeof(buf), "FPS %s   CPU %d%%   Java %zuK   RAM %s", fps, shown_busy, heap_used() / 1024, ram);
    int tw = gfx_text_width(FONT_SMALL, buf) + 16, th = gfx_font_height(FONT_SMALL) + 8;
    gfx_fill_rect(8, 8, tw, th, RGB(0, 0, 0));
    gfx_text(FONT_SMALL, 16, 12, 0, ALIGN_LEFT, shown_fps < 20 ? COL_WARN : COL_TEXT, buf);
}

static void draw_game(void);

void emu_draw(void) {
    gfx_clear(COL_BG);
    if (!running)
        return;
    draw_game();
    // Khung hình kéo dài (tính từ lần vẽ trước): ghi từng phần, phần còn lại là giao diện + chờ vsync
    phase(PH_UI);
    Uint64 now = SDL_GetPerformanceCounter(), prev = main_beat;
    main_beat = now;
    if (prev) {
        double gap = ticks_ms(prev, now);
        if (gap > STALL_MS)
            stall_log("khung hinh %.0f ms: xu ly phim %.0f, cho khoa khung hinh %.0f, ve %.0f, giao dien / vsync %.0f",
                      gap, ph_ms[PH_UPDATE], ph_ms[PH_FB_WAIT], ph_ms[PH_DRAW], ph_ms[PH_UI]);
    }
    memset(ph_ms, 0, sizeof(ph_ms));
}

static void draw_game(void) {
    int w, h;
    bool dirty;
    phase(PH_FB_WAIT);
    Uint64 tl0 = SDL_GetPerformanceCounter();
    const uint32_t *fb = midp_framebuffer_lock(&w, &h, &dirty);
    Uint64 tl1 = SDL_GetPerformanceCounter();
    phase(PH_DRAW);
    double now_ms = (double)tl1 * 1000.0 / (double)SDL_GetPerformanceFrequency();
    bool shown = fb && dirty;     // screen_img / hires_img có ảnh mới
    if (fb && dirty) {
        int k = 0;
        const uint32_t *hi = hires_img ? midp_framebuffer_hires(&k) : NULL;
        bool use_hi = hi && k == hires_k;
        if (interp_on && frameinterp_push(fb, w, h, use_hi ? hi : NULL, k, now_ms)) {
            shown = false;      // frameinterp_frame quyết định hiện gì
        } else {
            show_hires = use_hi;
            gfx_image_update(show_hires ? hires_img : screen_img, show_hires ? hi : fb);
        }
    }
    midp_framebuffer_unlock();
    // Ngoài khoá framebuffer: ước lượng chuyển động (khi có khung mới) và dựng khung ở thời điểm này
    if (interp_on) {
        bool hi;
        const uint32_t *img = frameinterp_frame(now_ms, &hi);
        if (img) {
            show_hires = hi;
            gfx_image_update(hi ? hires_img : screen_img, img);
            shown = true;
        }
    }
    Uint64 tl2 = SDL_GetPerformanceCounter();
    double f = 1000.0 / SDL_GetPerformanceFrequency();
    if ((tl2 - tl0) * f > 5)
        vm_prof_log("fb chờ khoá %.1f ms, upload %.1f ms", (tl1 - tl0) * f, (tl2 - tl1) * f);
    // Nền đen dưới khung hình (điểm ảnh của game có thể chưa đặt alpha)
    gfx_fill_rect(dst.x, dst.y, dst.w, dst.h, RGB(0, 0, 0));
    if (show_hires) {
        gfx_draw_image(hires_img, dst.x, dst.y, dst.w, dst.h);
    } else if (sharp_img) {
        if ((shown || sharp_dirty) && gfx_image_upscale(screen_img, sharp_img))
            sharp_dirty = false;
        gfx_draw_image(sharp_dirty ? screen_img : sharp_img, dst.x, dst.y, dst.w, dst.h);
    } else {
        gfx_draw_image(screen_img, dst.x, dst.y, dst.w, dst.h);
    }
    // Bảng phím nằm cùng chỗ với phím ảo bên trái
    if (settings()->show_help && !vpad_enabled())
        draw_help();
    vpad_draw();
    if (!input_has_controller()) {
        gfx_fill_rect(TOUCH_EXIT_X, TOUCH_EXIT_Y, TOUCH_EXIT_SIZE, TOUCH_EXIT_SIZE, (SDL_Color){ 0x30, 0x30, 0x30, 200 });
        gfx_text(FONT_LARGE, TOUCH_EXIT_X + TOUCH_EXIT_SIZE / 2,
                 TOUCH_EXIT_Y + (TOUCH_EXIT_SIZE - gfx_font_height(FONT_LARGE)) / 2, 0, ALIGN_CENTER, COL_TEXT, "×");
    }
    vkb_draw();
    draw_stats(fb && dirty, shown);

    const char *note = toast_until && !SDL_TICKS_PASSED(SDL_GetTicks(), toast_until) ? toast : NULL;
    if (note) {
        int tw = gfx_text_width(FONT_NORMAL, note) + 80, th = 56;
        if (tw > SCREEN_W - 40)
            tw = SCREEN_W - 40;
        gfx_fill_rect((SCREEN_W - tw) / 2, 24, tw, th, RGB(0x30, 0x30, 0x30));
        gfx_text(FONT_NORMAL, SCREEN_W / 2, 24 + (th - gfx_font_height(FONT_NORMAL)) / 2, tw - 40, ALIGN_CENTER,
                 COL_TEXT, note);
    }

    if (exit_confirm_until && !SDL_TICKS_PASSED(SDL_GetTicks(), exit_confirm_until)) {
        const char *msg = tr(input_has_controller() ? S_EXIT_CONFIRM : S_EXIT_CONFIRM_TOUCH);
        int tw = gfx_text_width(FONT_NORMAL, msg) + 80, th = 56;
        gfx_fill_rect((SCREEN_W - tw) / 2, SCREEN_H - th - 24, tw, th, RGB(0x30, 0x30, 0x30));
        gfx_text(FONT_NORMAL, SCREEN_W / 2, SCREEN_H - th - 24 + (th - gfx_font_height(FONT_NORMAL)) / 2, 0,
                 ALIGN_CENTER, COL_WARN, msg);
    }
}
