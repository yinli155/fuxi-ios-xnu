/*
 * libhakios.dylib: code of ours inside stock Darwin programs.
 *
 * launchd starts the jobs named in INJECT (see build.sh / mkjobs.py) with
 * DYLD_INSERT_LIBRARIES pointing here; dyld honours that because the kernel's AMFI stand-in
 * says so. What is done depends on the program:
 *
 *   backboardd   the window server (CoreAnimation in QuartzCore). There is no GPU, so the
 *                render server must use CoreAnimation's own software rasterizer, and we want to
 *                see why a frame is or is not drawn. The C++ objects are reached by replacing
 *                entries of their virtual tables.
 *                It is also where input enters the system: backboardd is the HID event server,
 *                and without Apple's multitouch driver it has no touch screen. We give it one:
 *                a "virtual" HID service that turns the samples of /dev/hakios-touch into the
 *                events that driver would have sent.
 *
 *                And it does not wait five seconds for an ambient light sensor.
 *
 *   containermanagerd (both of them)
 *                They ask the user manager for the "personas" of the user, of which this
 *                system has none, twenty times a second apart before they give up -- and
 *                everything that needs a container (the window server, for one) waits with
 *                them. Told that personas are not supported, they do not ask.
 *
 * Addresses of things inside the dyld shared cache are those of Darwin userland 16.5 (20F66) for iPhone10,3;
 * every one is checked against what is expected to be there before it is touched.
 */
#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <notify.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <sys/sysctl.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include "hakios.gl.h"
#include "hakios.input.h"
#include "fuxi_upstream_trace.h"

extern const void *_dyld_get_shared_cache_range(size_t *length);

#define CACHE_BASE 0x180000000UL                /* where the cache was built to be, before the slide */
#define HAKIOS_GL "/redwood/lib/libhakios.gl.dylib"

static uintptr_t slide;

static void
say(const char *format, ...)
{
	char line[256];
	va_list ap;
	int n;

	va_start(ap, format);
	n = vsnprintf(line, sizeof(line), format, ap);
	va_end(ap);
	if (n > (int)sizeof(line) - 1) {
		n = sizeof(line) - 1;
	}
	write(2, line, (size_t)n);
}

/* Replace one entry of a virtual table (unslid address `slot`) that must now hold `expected`. */
static void *
replace_virtual(const char *what, uintptr_t slot, uintptr_t expected, void *replacement)
{
	uintptr_t *entry = (uintptr_t *)(slot + slide);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);
	kern_return_t kr;
	void *original;

	if (*entry != expected + slide) {
		say("hakios: %s: found %#lx, expected %#lx; left alone\n", what, *entry - slide, expected);
		return NULL;
	}
	/* the tables are in read-only memory shared by every process: get a private writable copy of the page */
	kr = vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (kr != KERN_SUCCESS) {
		say("hakios: %s: cannot make the table writable (%d)\n", what, kr);
		return NULL;
	}
	original = (void *)*entry;
	*entry = (uintptr_t)replacement;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	return original;
}

/* ---- backboardd: CA::WindowServer ------------------------------------------------------------ */

#define VT_APPLE_CLCD_DISPLAY   0x1d5b44520UL   /* vtable for CA::WindowServer::AppleCLCDDisplay */
#define VT_EAGL_SERVER          0x1d5b45c58UL   /* vtable for CA::WindowServer::EAGLServer */
#define VSLOT(vtable, offset)   ((vtable) + 0x10 + (offset))

#define DISPLAY_FLAGS(display)  (*(uint64_t *)((char *)(display) + 0x9f2))
#define DISPLAY_B233(display)   (*(uint8_t *)((char *)(display) + 0x233))

static int (*orig_is_ready)(void *display);
static int (*orig_ignore_update_p)(void *display, void *update);
static uintptr_t (*orig_begin_update)(void *display, void *update);
static uintptr_t (*orig_finish_update)(void *display, void *update, unsigned flags);
static void *(*orig_renderer)(void *server);
static uintptr_t (*orig_render_update)(void *server, void *update, unsigned *flags);

static unsigned calls_ready, calls_ignore, calls_begin, calls_finish, calls_render;
static int last_ready = -1, last_ignore = -1;

static int
my_is_ready(void *display)
{
	int ready = orig_is_ready(display);

	if (ready != last_ready || calls_ready < 3) {
		say("hakios: is_ready -> %d (call %u, flags %#llx, b233 %#x)\n", ready, calls_ready,
		    (unsigned long long)DISPLAY_FLAGS(display), DISPLAY_B233(display));
		last_ready = ready;
	}
	calls_ready++;
	return ready;
}

static int
my_ignore_update_p(void *display, void *update)
{
	int ignore = orig_ignore_update_p(display, update) & 1;

	if (ignore != last_ignore || calls_ignore < 3) {
		uint64_t *q = (uint64_t *)((char *)display + 0x220);

		say("hakios: ignore_update_p -> %d (call %u, flags %#llx, update flags %#x)\n", ignore, calls_ignore,
		    (unsigned long long)DISPLAY_FLAGS(display), *(uint32_t *)((char *)update + 0xf0));
		say("hakios:   display +0x220: %#llx %#llx %#llx %#llx %#llx %#llx\n", (unsigned long long)q[0],
		    (unsigned long long)q[1], (unsigned long long)q[2], (unsigned long long)q[3], (unsigned long long)q[4],
		    (unsigned long long)q[5]);
		last_ignore = ignore;
	}
	calls_ignore++;
	return ignore;
}

static uintptr_t
my_begin_update(void *display, void *update)
{
	uintptr_t r = orig_begin_update(display, update);

	if (calls_begin++ < 6) {
		say("hakios: begin_update -> %#lx (flags %#llx)\n", r, (unsigned long long)DISPLAY_FLAGS(display));
	}
	return r;
}

static uintptr_t
my_finish_update(void *display, void *update, unsigned flags)
{
	uintptr_t r = orig_finish_update(display, update, flags);

	if (calls_finish++ < 6) {
		say("hakios: finish_update(%#x) -> %#lx\n", flags, r);
	}
	return r;
}

/*
 * Every frame the server asks for its renderer, and while there is none it tries again to make a
 * Metal and then an OpenGL ES context, which costs a lot and cannot succeed here. One try is enough:
 * without a renderer the server draws with CA::WindowServer::Server::sw_renderer().
 */
static void *
my_renderer(void *server)
{
	static int failed, said;
	void *renderer;

	if (failed) {
		return NULL;
	}
	renderer = orig_renderer(server);
	if (renderer == NULL) {
		failed = 1;
		say("hakios: no accelerated renderer; the software one will draw\n");
	} else if (!said) {
		said = 1;
		say("hakios: the server has an accelerated renderer (%p)\n", renderer);
	}
	return renderer;
}

static uintptr_t
my_render_update(void *server, void *update, unsigned *flags)
{
	uintptr_t r = orig_render_update(server, update, flags);

	if (calls_render++ < 6) {
		say("hakios: render_update -> %#lx (flags %#x)\n", r, flags ? *flags : 0);
	}
	return r;
}

/*
 * CoreAnimation draws a layer's pixels with one of ninety "functions" (a fragment shader each: an
 * image as it is, an image through a colour matrix, a blur of so many samples, ...), and asks
 * its renderer which of them it has. Its OpenGL ES renderer has not half of them (the Metal one
 * has all). Which ones are asked for and missing is worth knowing: said once each.
 * (The last of the ninety, "cst", is not asked about: the OpenGL ES renderer draws it with no
 * program at all. The lock screen's wallpaper goes that way; see plain_draw_begin() in eagl.c.)
 */
#define VT_GLES_CONTEXT         0x1d5b3b540UL   /* vtable for CA::OGL::GLESContext */

static int gl_loaded;                           /* CoreAnimation draws with OpenGL ES (opengl_es() below) */
static void (*gl_function_refused)(unsigned function);  /* our OpenGL ES library keeps count (eagl.c, the census) */
static int (*orig_function_supported)(void *context);

/*
 * Boot-arg glyes=N[,N...]: the renderer is made to answer that it has those functions after all.
 * It has no shader for them, so CoreAnimation draws them with no program -- which is the way the
 * functions it never asks about are drawn, and which our OpenGL ES library stands in for
 * (eagl.c, plain_draw_begin()); without this, what needs such a function is not drawn at all.
 * For finding out what a missing function is for: with it the draw is made, its numbers arrive
 * (function_uniform below), and the picture says whether the thing was that function's.
 */
/*
 * Saying yes to a function the renderer has no shader for is not enough and not safe. Told yes for
 * "sb3" (40) -- the four samples of a shadow's blur, which our OpenGL ES library has a stand-in for
 * (eagl.c, blur4_fragment) -- CoreAnimation takes the way of one it has a shader for, finds none,
 * and the window server dies; it came back every half a minute, with SpringBoard after it, and the
 * stand-in was never reached: a function it asks about and is told yes to is not one it draws with
 * no program. What is needed is to hand it a program where it looks for one, which is another
 * entry of the same table. Until then it is told the truth, and what needs that function is not
 * drawn -- the shadow under a card of the switcher of running applications.
 */
/*
 * Where the window server died. Its crash reports never arrive here -- the kernel says "Failed to
 * send exception EXC_CORPSE_NOTIFY" and that is the end of it -- so a SIGSEGV in CoreAnimation has
 * been a silent restart every half a minute with nothing to go on. This turns one into a line: the
 * address it touched and where it was, both as they would be in the shared cache as built, which
 * "ipsw dyld a2s" turns into a name. Then the signal is let through to kill the process as before.
 */
static void
say_the_fault(int signal_number, siginfo_t *info, void *context_in)
{
	ucontext_t *context = context_in;
	uintptr_t pc = 0, lr = 0;

	if (context != NULL && context->uc_mcontext != NULL) {
		pc = (uintptr_t)context->uc_mcontext->__ss.__pc;
		lr = (uintptr_t)context->uc_mcontext->__ss.__lr;
	}
	/*
	 * And who called, by walking the frame pointers: on arm64 each frame holds the previous one
	 * at [fp] and its return address at [fp + 8]. The crash itself is usually in a library
	 * function -- strdup of a null name, say -- and the frame that matters is two or three up.
	 */
	char frames[8 * 20 + 1] = "";
	size_t used = 0;
	uintptr_t fp = context != NULL && context->uc_mcontext != NULL ? (uintptr_t)context->uc_mcontext->__ss.__fp : 0;

	for (unsigned i = 0; i < 8 && fp != 0 && (fp & 7) == 0; i++) {
		uintptr_t next = ((uintptr_t *)fp)[0], ret = ((uintptr_t *)fp)[1];

		if (ret == 0) {
			break;
		}
		used += (size_t)snprintf(frames + used, sizeof(frames) - used, " %#lx", ret - slide);
		fp = next > fp ? next : 0;      /* the chain only ever goes up the stack */
	}
	say("hakios: signal %d at %p, pc %#lx, lr %#lx, called from%s (unslid)\n", signal_number,
	    info != NULL ? info->si_addr : NULL, pc - slide, lr - slide, frames);
	signal(signal_number, SIG_DFL);
	raise(signal_number);
}

static void
watch_for_faults(void)
{
	struct sigaction action;

	memset(&action, 0, sizeof(action));
	action.sa_sigaction = say_the_fault;
	action.sa_flags = SA_SIGINFO | SA_RESETHAND;
	sigaction(SIGSEGV, &action, NULL);
	sigaction(SIGBUS, &action, NULL);
	/* An Objective-C exception that nobody catches ends in abort(), not in a fault, and a program
	   that dies that way says nothing at all here -- a run that restarted a daemon 31 times was
	   silent until these three were watched as well. */
	sigaction(SIGABRT, &action, NULL);
	sigaction(SIGILL, &action, NULL);
	sigaction(SIGTRAP, &action, NULL);
}

/*
 * CoreAnimation's OpenGL ES renderer keeps the source of one fragment shader per function in a
 * table of its own -- unslid 0x1d5b54790, indexed by the function's number -- and the functions it
 * has no shader for are null entries there. That is the whole of "the renderer has no function
 * 40": GLContext::create_shader takes the source from that table, and function_supported answers
 * from the same place. Made to answer yes without the entry, create_shader hands the null to
 * strdup and the window server dies in strlen, which is what glyes=40 did for a whole afternoon.
 *
 * So the way to give the renderer a function is to give it a source. "sb3" (40) is the single
 * pass of a blur -- GaussianBlurFilter::render -> Context::blur_surface ->
 * BlurState::single_pass_blur -- the one that lays the shadow under a card of the switcher of
 * running applications. It is given the same four places as "ds4" (26) and has no weights of its
 * own, so this is ds4's own shader with the weights taken out, in the dialect the others are
 * written in (sampler2DRect, varying, gl_FragData -- the preamble is added by the renderer).
 *
 * Where this stands. With the entry filled the window server no longer dies: thirty-odd crashes a
 * run become none, with glyes=40 as well, and the function really is drawn -- the renderer rewrites
 * our source into its own dialect (sampler2DRect becomes sampler2D) and compiles it, and the
 * picture changes by a level or two across the whole screen where before it did not change at all.
 *
 * What it does not do is bring back a shadow, and the reason is that none was missing. This
 * function was taken up because a note here said the shadow under a card of the switcher was not
 * drawn; that note was reasoning from "the function is refused", not an observation. Against the
 * same frame drawn by CoreAnimation's software renderer -- which draws everything correctly, only
 * slowly -- the edge of a card is the same to the level: 18, 17, 17, then the card. There is no
 * soft falloff there in either, so there is nothing of that kind to restore.
 *
 * Its effect is nil for a second reason worth writing down: the four places reach the shader as
 * varyings that a vertex shader computes from "uniform highp vec2 offset[4]", and the two groups
 * of four numbers function_uniform delivers for it are of the order of 5e-19 -- zero, for a
 * blur. CoreAnimation asks for the single-pass blur exactly when the radius is too small to need
 * the multi-pass one, so the four samples coincide and the pass copies what it was given.
 */
#define CA_SHADER_TABLE         0x1d5b54790UL

static const char shadow_blur_source[] =
    "uniform lowp sampler2DRect texture0;\n"
    "varying highp vec2 texcoord0, texcoord1, texcoord2, texcoord3;\n"
    "void main () {\n"
    "  lowp vec4 q0, q1, q2, q3;\n"
    "  q0 = texture2DRect(texture0, texcoord0);\n"
    "  q1 = texture2DRect(texture0, texcoord1);\n"
    "  q2 = texture2DRect(texture0, texcoord2);\n"
    "  q3 = texture2DRect(texture0, texcoord3);\n"
    "  gl_FragData[0] = (q0 + q1 + q2 + q3) * 0.25;\n"
    "}\n";

static void
give_the_renderer_a_shader(unsigned function, const char *source)
{
	uintptr_t *entry = (uintptr_t *)(CA_SHADER_TABLE + slide + 8 * (uintptr_t)function);
	vm_address_t page = (vm_address_t)entry & ~(vm_address_t)(vm_page_size - 1);

	if (*entry != 0) {
		say("hakios: CoreAnimation's function %u has a shader of its own; left alone\n", function);
		return;
	}
	/* the table is read-only memory shared by every process: a private writable copy of the page */
	if (vm_protect(mach_task_self(), page, vm_page_size, FALSE,
	    VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
		say("hakios: CoreAnimation's function %u: cannot make the table of shaders writable\n", function);
		return;
	}
	*entry = (uintptr_t)source;
	vm_protect(mach_task_self(), page, vm_page_size, FALSE, VM_PROT_READ);
	say("hakios: CoreAnimation's function %u (\"sb3\") is given a shader of ours\n", function);
}

static uint8_t say_yes[90];
static int compile_shaders_said;                /* boot-arg glcompile=1: write down every shader source */

static void
functions_said_yes(const char *arguments)
{
	static const char names[] = HAKIOS_CA_FUNCTIONS;
	const char *argument = strstr(arguments, "glno=");

	/* glno=N[,N...]: and the other way about, for seeing what a function of ours stands in for */
	for (argument = argument != NULL ? argument + 5 : NULL; argument != NULL && *argument >= '0' && *argument <= '9';) {
		unsigned function = (unsigned)strtoul(argument, (char **)&argument, 10);

		if (function < 90) {
			say_yes[function] = 0;
			say("hakios: the renderer will not answer that it has CoreAnimation's function %u (\"%.3s\")\n",
			    function, names + 4 * function);
		}
		argument = *argument == ',' ? argument + 1 : NULL;
	}
	argument = strstr(arguments, "glyes=");
	for (argument = argument != NULL ? argument + 6 : NULL; argument != NULL && *argument >= '0' && *argument <= '9';) {
		unsigned function = (unsigned)strtoul(argument, (char **)&argument, 10);

		if (function < 90) {
			say_yes[function] = 1;
			say("hakios: the renderer will answer that it has CoreAnimation's function %u (\"%.3s\")\n",
			    function, names + 4 * function);
		}
		argument = *argument == ',' ? argument + 1 : NULL;
	}
}

/*
 * CA::OGL::Context::compile_shader(const char *) -- slot 0x060 of the same table. The OpenGL ES
 * renderer does not carry its shaders ready-made: it assembles the text of each from a preamble
 * (GLESContext::shader_preamble, slot 0x400) and pieces chosen by what the draw needs, and
 * compiles it here. That makes this the place where it looks for a program, and therefore the
 * place where one can be handed to it for a function it has no pieces for ("sb3", 40: the four
 * samples of a shadow's blur, missing under the cards of the switcher). This writes down what it
 * is asked to compile, so that a run with glyes=40 says whether a source is assembled at all
 * before the window server dies, and what it looks like if so.
 */
static uintptr_t (*orig_compile_shader)(void *context, const char *source);

static uintptr_t
my_compile_shader(void *context, const char *source)
{
	static unsigned told, seen;

	/* that it is called at all is worth one line, because a renderer that compiles nothing here
	   would mean the text is assembled and compiled somewhere this table does not reach */
	if (seen++ == 0) {
		say("hakios: CoreAnimation compiles its shaders through the table (the first of them, %zu characters)\n",
		    source != NULL ? strlen(source) : 0);
	}
	if (compile_shaders_said && told < 24) {
		told++;
		say("hakios: CoreAnimation compiles a shader, %zu characters:\n", source != NULL ? strlen(source) : 0);
		for (size_t at = 0, length = source != NULL ? strlen(source) : 0; at < length; at += 700) {
			say("hakios:  %.700s\n", source + at);
		}
	}
	return orig_compile_shader(context, source);
}

static int
my_function_supported(void *context)
{
	static const char names[] = HAKIOS_CA_FUNCTIONS;
	static uint8_t said[256];
	int supported = orig_function_supported(context);
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	if (!supported && function < 90 && say_yes[function] && gl_loaded) {
		if (!said[function]) {
			said[function] = 1;
			say("hakios: CoreAnimation's function %u (\"%.3s\"): the renderer is made to say it has it\n",
			    function, names + 4 * function);
		}
		return 1;
	}
	if (!supported && gl_function_refused != NULL) {
		gl_function_refused(function);
	}
	if (!supported && !said[function]) {
		said[function] = 1;
		say("hakios: CoreAnimation's OpenGL ES renderer has no function %u (\"%.3s\"): what needs it is not drawn\n",
		    function, function < 90 ? names + 4 * function : "?");
	}
	return supported;
}

/*
 * A function that takes numbers besides its textures (a colour matrix, say) is given them through
 * GLContext::function_uniform(), which hands them to the function's shader. The functions the
 * OpenGL ES renderer has no shader for are drawn all the same, with no program, and their numbers
 * go nowhere. Our OpenGL ES library draws some of those with programs of its own (eagl.c,
 * plain_draw_begin()): it is told the numbers here, and with them the context, in which it
 * finds which function a draw is.
 */
static void (*orig_function_uniform)(void *context, unsigned index, size_t components, size_t count, const float *values);
static void (*gl_function_values)(void *context, unsigned function, unsigned index, size_t components, size_t count,
    const float *values);

static void
my_function_uniform(void *context, unsigned index, size_t components, size_t count, const float *values)
{
	uint8_t function = *(*(uint8_t **)((char *)context + 0x10) + 0x10);

	/*
	 * Who is calling. Told yes for a function it has no shader for (glyes=40), CoreAnimation gets
	 * this far -- it hands the function its numbers -- and then dies in whatever comes next, which
	 * is where it takes the program for the function out of a table of its own. These addresses,
	 * unslid, name that caller for "ipsw dyld a2s", and it is the only thread to pull: nothing is
	 * ever compiled for the function (no shader arrives at our library), and the compiler is not
	 * reached through the renderer's table either.
	 */
	if (say_yes[function < 90 ? function : 0]) {
		static uint8_t told[90];

		if (function < 90 && !told[function]) {
			told[function] = 1;
			say("hakios: function %u takes its numbers from %#lx %#lx %#lx\n", function,
			    (uintptr_t)__builtin_return_address(0) - slide,
			    (uintptr_t)__builtin_return_address(1) - slide,
			    (uintptr_t)__builtin_return_address(2) - slide);
		}
	}
	if (gl_function_values != NULL) {
		gl_function_values(context, function, index, components, count, values);
	}
	orig_function_uniform(context, index, components, count, values);
}

static void
window_server_fixes(void)
{
	orig_is_ready = replace_virtual("is_ready", VSLOT(VT_APPLE_CLCD_DISPLAY, 0xb0), 0x1882f0908UL, my_is_ready);
	orig_ignore_update_p = replace_virtual("ignore_update_p", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x138), 0x1882e0c90UL,
	    my_ignore_update_p);
	orig_begin_update = replace_virtual("begin_update", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x170), 0x1882ddda4UL,
	    my_begin_update);
	orig_finish_update = replace_virtual("finish_update", VSLOT(VT_APPLE_CLCD_DISPLAY, 0x178), 0x1882c8568UL,
	    my_finish_update);
	orig_renderer = replace_virtual("renderer", VSLOT(VT_EAGL_SERVER, 0x1a0), 0x1882e2548UL, my_renderer);
	orig_render_update = replace_virtual("render_update", VSLOT(VT_EAGL_SERVER, 0x178), 0x18835770cUL,
	    my_render_update);
	if (gl_loaded) {
		orig_function_supported = replace_virtual("function_supported", VSLOT(VT_GLES_CONTEXT, 0x378), 0x1884a9308UL,
		    my_function_supported);
		if (gl_function_values != NULL) {
			orig_function_uniform = replace_virtual("function_uniform", VSLOT(VT_GLES_CONTEXT, 0x388), 0x1884a9350UL,
			    my_function_uniform);
		}
		/* always, because the boot-args are read in another place than this and the order of the
		   two is not ours to rely on; the hook writes nothing unless glcompile=1 */
		orig_compile_shader = (uintptr_t (*)(void *, const char *))replace_virtual("compile_shader",
		    VSLOT(VT_GLES_CONTEXT, 0x060), 0x1883fc808UL, my_compile_shader);
		say("hakios: the shader compiler of CoreAnimation is %s\n", orig_compile_shader ? "watched" : "NOT watched");
		watch_for_faults();
		{
			char arguments[1024] = "";
			size_t size = sizeof(arguments) - 1;

			if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 &&
			    strstr(arguments, "glsb3=1") != NULL) {
				give_the_renderer_a_shader(40, shadow_blur_source);
			}
		}
	}
	say("hakios: window server hooks %s\n", orig_is_ready && orig_ignore_update_p && orig_begin_update &&
	    orig_finish_update && orig_renderer && orig_render_update ? "installed" : "INCOMPLETE");
}

/* ---- backboardd: no ambient light sensor ------------------------------------------------------------ */

/* The fuxi digitizer needs the HID system to be up before registration and
 * must be present before backboardd starts processing input. The display
 * and the digitizer can initialize concurrently between those two points. */
static dispatch_semaphore_t hid_open_phase;
static dispatch_group_t screen_publication;
static bool screen_published;
static bool coordinate_hid_start;
static bool hid_started, hid_brightness_deferred;
static dispatch_time_t hid_publication_deadline;
static void (*native_hid_start)(id, SEL), (*native_hid_process)(id, SEL);
static uint64_t fx_time_us(void);

static void
publish_input_result(bool ready)
{
	if (coordinate_hid_start) {
		__atomic_store_n(&screen_published, ready, __ATOMIC_RELEASE);
		dispatch_group_leave(screen_publication);
	}
}

static void
wait_for_digitizer(dispatch_time_t deadline, const char *phase)
{
	uint64_t begin = fx_time_us();
	long timeout = dispatch_group_wait(screen_publication, deadline);
	say("hakios: fuxi backlight: HID ready=%d timeout=%ld wait_us=%llu phase=%s begin=%llu\n",
	    __atomic_load_n(&screen_published, __ATOMIC_ACQUIRE), timeout, fx_time_us() - begin, phase, begin);
}

static void
wait_for_screen_publication(__unused id self, __unused SEL selector)
{
	dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC);
	if (native_hid_process && pthread_main_np() && hid_started) {
		if (!hid_brightness_deferred) {
			hid_publication_deadline = deadline;
			hid_brightness_deferred = true;
			say("hakios: fuxi input: backlight continued at=%llu\n", fx_time_us());
		}
		return;
	}
	dispatch_semaphore_signal(hid_open_phase);
	wait_for_digitizer(deadline, "backlight");
}

static void
start_digitizer_after_hid(id self, SEL cmd)
{
	native_hid_start(self, cmd);
	if (pthread_main_np() && !hid_started) {
		hid_started = true;
		dispatch_semaphore_signal(hid_open_phase);
		say("hakios: fuxi input: HID started at=%llu\n", fx_time_us());
	}
}

static void
start_processing_with_digitizer(id self, SEL cmd)
{
	if (pthread_main_np() && hid_brightness_deferred) {
		hid_brightness_deferred = false;
		wait_for_digitizer(hid_publication_deadline, "event-processing");
	}
	native_hid_process(self, cmd);
}

/* These are relative offsets in the 20F66 backboardd executable, distinct
 * from the shared-cache slide used to check CoreBrightness below. */
static Method
hid_start_method(Class cls, const char *name, uintptr_t offset)
{
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(name)) : NULL;
	Dl_info info = {0};
	IMP imp = m ? method_getImplementation(m) : NULL;
	if (!imp || method_getNumberOfArguments(m) != 2 || !dladdr((void *)imp, &info) ||
	    !info.dli_fbase || !info.dli_fname || strcmp(info.dli_fname, "/usr/libexec/backboardd") ||
	    (uintptr_t)imp - (uintptr_t)info.dli_fbase != offset ||
	    strcmp(method_getTypeEncoding(m), "v16@0:8")) return NULL;
	return m;
}

static bool
configure_fuxi_backlight(void)
{
	Class cls = objc_getClass("BLControl");
	if (cls == NULL) {
		dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness", RTLD_LAZY);
		cls = objc_getClass("BLControl");
	}
	Method method = cls ? class_getInstanceMethod(cls, sel_registerName("waitForALSArrival")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;
	char ret[8] = {0};
	if (original == NULL || (uintptr_t)original != 0x1af043734UL + slide ||
	    method_getNumberOfArguments(method) != 2)
		return false;
	method_getReturnType(method, ret, sizeof(ret));
	if (strcmp(ret, "v") != 0)
		return false;
	hid_open_phase = dispatch_semaphore_create(0);
	screen_publication = dispatch_group_create();
	if (!hid_open_phase || !screen_publication)
		return false;
	dispatch_group_enter(screen_publication);
	Class hid = objc_getClass("BKHIDSystemInterface");
	Method start = hid_start_method(hid, "startHIDSystem", 0x8778c);
	Method process = hid_start_method(hid, "startEventProcessing", 0x8779c);
	if (start && process) {
		native_hid_start = (void (*)(id, SEL))method_getImplementation(start);
		native_hid_process = (void (*)(id, SEL))method_getImplementation(process);
		method_setImplementation(start, (IMP)start_digitizer_after_hid);
		method_setImplementation(process, (IMP)start_processing_with_digitizer);
	}
	method_setImplementation(method, (IMP)wait_for_screen_publication);
	return true;
}

/* ---- backboardd: the touch screen and the buttons ---------------------------------------------- */

/* IOKit's HID event system, the part that has no public header on Darwin (prototypes checked against 20F66) */
typedef struct __IOHIDEvent *IOHIDEventRef;
typedef struct __IOHIDEventSystemClient *IOHIDEventSystemClientRef;
typedef struct __IOHIDServiceClient *IOHIDServiceClientRef;

/* IOHIDVirtualServiceClientCallbacksV2 */
struct virtual_service_callbacks {
	uint64_t version;               /* 2 */
	void (*notification)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, CFDictionaryRef property);
	Boolean (*setProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key, CFTypeRef value);
	CFTypeRef (*copyProperty)(void *target, void *refcon, IOHIDServiceClientRef service, CFStringRef key);
	IOHIDEventRef (*copyEvent)(void *target, void *refcon, IOHIDServiceClientRef service, uint32_t type, IOHIDEventRef matching, uint32_t options);
	int (*setOutputEvent)(void *target, void *refcon, IOHIDServiceClientRef service, IOHIDEventRef event);
	CFTypeRef (*copyMatchingEvent)(void *target, void *refcon, IOHIDServiceClientRef service, CFDictionaryRef matching);
};

extern IOHIDEventSystemClientRef IOHIDEventSystemClientCreateWithType(CFAllocatorRef allocator, int type, CFDictionaryRef attributes);
extern void IOHIDEventSystemClientScheduleWithDispatchQueue(IOHIDEventSystemClientRef client, dispatch_queue_t queue);
extern IOHIDServiceClientRef IOHIDVirtualServiceClientCreateWithCallbacks(IOHIDEventSystemClientRef client, CFDictionaryRef attributes,
    const struct virtual_service_callbacks *callbacks, void *target, void *refcon);
extern Boolean IOHIDVirtualServiceClientRemove(IOHIDServiceClientRef service);
extern Boolean IOHIDVirtualServiceClientDispatchEvent(IOHIDServiceClientRef service, IOHIDEventRef event);
extern IOHIDEventRef IOHIDEventCreateDigitizerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t transducer, uint32_t index,
    uint32_t identity, uint32_t event_mask, uint32_t button_mask, double x, double y, double z, double tip_pressure,
    double barrel_pressure, double twist, Boolean range, Boolean touch, uint32_t options);
extern IOHIDEventRef IOHIDEventCreateDigitizerFingerEvent(CFAllocatorRef allocator, uint64_t time, uint32_t index, uint32_t identity,
    uint32_t event_mask, double x, double y, double z, double tip_pressure, double twist, Boolean range, Boolean touch,
    uint32_t options);
extern IOHIDEventRef IOHIDEventCreateKeyboardEvent(CFAllocatorRef allocator, uint64_t time, uint32_t usage_page, uint32_t usage,
    Boolean down, uint32_t options);
extern void IOHIDEventAppendEvent(IOHIDEventRef parent, IOHIDEventRef child, uint32_t options);
extern void IOHIDEventSetIntegerValue(IOHIDEventRef event, uint32_t field, CFIndex value);

#define HID_CLIENT_SIMPLE               4       /* a client that only sends */
#define HID_CLIENT_RATE_CONTROLLED      3       /* what IOHIDEventSystemClientCreate() makes */
#define HID_PAGE_DIGITIZER              0x0d
#define HID_USAGE_TOUCH_SCREEN          0x04
#define HID_PAGE_CONSUMER               0x0c
#define HID_USAGE_CONSUMER_CONTROL      0x01
#define HID_USAGE_POWER                 0x30    /* the lock button */
#define HID_USAGE_MENU                  0x40    /* the home button */
#define HID_USAGE_VOLUME_UP             0xe9
#define HID_USAGE_VOLUME_DOWN           0xea
#define DIGITIZER_HAND                  3       /* kIOHIDDigitizerTransducerTypeHand */
#define DIGITIZER_RANGE                 0x1     /* event mask: what has changed */
#define DIGITIZER_TOUCH                 0x2
#define DIGITIZER_POSITION              0x4
#define DIGITIZER_FROM_EDGE_TIP         0x800   /* not a change: this finger came in over an edge of the screen */
#define FIELD_IS_BUILT_IN               0x4
#define FIELD_DIGITIZER_DISPLAY_INTEGRATED 0xb0019

#define MAX_FINGERS     (HAKIOS_TOUCH_REPLAY_FINGER + 1)

/*
 * A finger that lands this close to an edge of the screen (a fraction of the width or the height)
 * is said to have come in over that edge. Apple's touch controller tells that from the shape of
 * the contact and marks the finger's events; UIKit's screen edge recognizers (the swipe up that
 * leaves an application, the swipe back in a navigation stack, the pull down from the top) take
 * no touch that is not so marked, whatever its path. All we have is where the finger landed.
 */
#define EDGE_SIDE       (16.0 / 375)
#define EDGE_TOP        (16.0 / 812)
#define EDGE_BOTTOM     (34.0 / 812)    /* the strip below the applications' content, where the home bar is */

static struct {
	bool touching, edge;
	double x, y;
} fingers[MAX_FINGERS];

static CFNumberRef
number(int value)
{
	return CFNumberCreate(NULL, kCFNumberIntType, &value);
}

/* A service of ours (the callbacks' refcon): what it says of itself, and whether the event server has taken it. */
struct service {
	CFMutableDictionaryRef properties;
	dispatch_semaphore_t acknowledgement;
	bool opened;
};

/* The properties of a service of ours; the event server asks for them one at a time. */
static CFTypeRef
service_copy_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key)
{
	static CFMutableSetRef asked;
	CFTypeRef value = CFDictionaryGetValue(((struct service *)refcon)->properties, key);

	if (asked == NULL) {
		asked = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (value == NULL && !CFSetContainsValue(asked, key) && CFSetGetCount(asked) < 40) {
		char name[96] = "?";

		CFSetAddValue(asked, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		say("hakios: input: the event server asks for property \"%s\", which we do not have\n", name);
	}
	return value ? CFRetain(value) : NULL;
}

/*
 * What the window server last asked of the touch screen ("TouchDetectionMode"), in the low
 * byte: 1 = report touches; TOUCH_MODE_WAKE while the display is off and a tap is to wake it
 * -- which Apple's multitouch controller then does on its own; TOUCH_MODE_OFF = nothing at
 * all. (Seen: 0xff and 0xfe during the boot, 0x1 with the display on, 0x1fe after the lock
 * button.)
 */
#define TOUCH_MODE_WAKE         0xfe
#define TOUCH_MODE_OFF          0xff
static volatile int touch_mode;
static volatile int current_graphics_orientation = 1;

/*
 * Broadcast backboardd's current GraphicsOrientation (1=Portrait, 2=UpsideDown,
 * 3=LandscapeRight, 4=LandscapeLeft) via a lock-free Darwin notification state so
 * replayd can attach exact FigTransformFlags for landscape recordings without IPC.
 */
static void
publish_display_orientation(int orient)
{
	static dispatch_once_t once;
	static int token = NOTIFY_TOKEN_INVALID;

	if (orient < 1 || orient > 4) {
		return;
	}
	__atomic_store_n(&current_graphics_orientation, orient, __ATOMIC_RELEASE);
	dispatch_once(&once, ^{
		int t = NOTIFY_TOKEN_INVALID;
		if (notify_register_check("com.hakios.display.orientation", &t) == NOTIFY_STATUS_OK) {
			token = t;
		}
	});
	if (token != NOTIFY_TOKEN_INVALID) {
		notify_set_state(token, (uint64_t)orient);
	}
}

/* What the event server tells a service of ours: said once per name, to learn what there is. */
static Boolean
service_set_property(__unused void *target, void *refcon, __unused IOHIDServiceClientRef service, CFStringRef key,
    CFTypeRef value)
{
	static CFMutableSetRef told;
	char name[96] = "?", text[160] = "?";
	CFStringRef description;

	/* the last thing the event server does when it opens a service; see make_service() */
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("DeviceOpenedByEventSystem")) &&
	    CFGetTypeID(value) == CFBooleanGetTypeID() && CFBooleanGetValue(value)) {
		struct service *s = refcon;
		if (!__atomic_exchange_n(&s->opened, true, __ATOMIC_ACQ_REL) && s->acknowledgement)
			dispatch_semaphore_signal(s->acknowledgement);
	}
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("TouchDetectionMode")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		int mode = 0;

		CFNumberGetValue(value, kCFNumberIntType, &mode);
		if (mode != touch_mode) {
			say("hakios: input: touch detection mode %#x\n", mode);
		}
		touch_mode = mode;
	}
	if (key != NULL && value != NULL && CFEqual(key, CFSTR("GraphicsOrientation")) && CFGetTypeID(value) == CFNumberGetTypeID()) {
		int orient = 0;

		if (CFNumberGetValue(value, kCFNumberIntType, &orient) && orient >= 1 && orient <= 4) {
			int prev = __atomic_load_n(&current_graphics_orientation, __ATOMIC_RELAXED);
			publish_display_orientation(orient);
			if (orient != prev) {
				say("hakios: input: graphics orientation %d -> %d\n", prev, orient);
			}
		}
	}
	if (told == NULL) {
		told = CFSetCreateMutable(NULL, 0, &kCFTypeSetCallBacks);
	}
	if (key != NULL && !CFSetContainsValue(told, key) && CFSetGetCount(told) < 24) {
		CFSetAddValue(told, key);
		CFStringGetCString(key, name, sizeof(name), kCFStringEncodingUTF8);
		description = value ? CFCopyDescription(value) : NULL;
		if (description != NULL) {
			CFStringGetCString(description, text, sizeof(text), kCFStringEncodingUTF8);
			CFRelease(description);
		}
		say("hakios: input: the event server sets \"%s\" = %s\n", name, text);
	}
	return true;
}

static void
service_notification(__unused void *target, __unused void *refcon, __unused IOHIDServiceClientRef service,
    __unused uint32_t type, __unused CFDictionaryRef property)
{
}

static const struct virtual_service_callbacks service_callbacks = {
	.version = 2, .notification = service_notification, .setProperty = service_set_property,
	.copyProperty = service_copy_property,
};

/*
 * A HID service of ours inside the event server: built in, with one usage.
 *
 * The event server is this very program, and it is still starting. A client that reaches it at
 * the wrong moment of that (backboardd's "HID system open ... start": the connection is made
 * and then replaced, "IOHIDEventSystemServer died. Reestablishing connection.") is left with a
 * service the server cannot talk to and never opens -- and a touch screen that backboardd waits
 * for in vain ("still waiting for a main screen digitizer"). When that moment comes depends on
 * how fast the machine is and on how many processors it has, so no fixed delay avoids it:
 * the service is made again until the server has opened it.
 */
#include "az_fuxi_touch_period.h"

static IOHIDServiceClientRef
make_service(IOHIDEventSystemClientRef client, const char *product, int page, int usage, bool display, int period_us)
{
	enum { attempts = 20 };
	struct service *registrations = calloc(attempts, sizeof(*registrations));
	if (!registrations) return NULL;
	dispatch_semaphore_t acknowledgement = dispatch_semaphore_create(0);
	IOHIDServiceClientRef service = NULL;
	CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFMutableDictionaryRef pair = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
	    &kCFTypeDictionaryValueCallBacks);
	CFStringRef name = CFStringCreateWithCString(NULL, product, kCFStringEncodingUTF8);
	CFNumberRef page_number = number(page), usage_number = number(usage), zero = number(0);
	CFArrayRef pairs;

	CFDictionarySetValue(pair, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(pair, CFSTR("DeviceUsage"), usage_number);
	pairs = CFArrayCreate(NULL, (const void **)&pair, 1, &kCFTypeArrayCallBacks);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("PrimaryUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePage"), page_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsage"), usage_number);
	CFDictionarySetValue(properties, CFSTR("DeviceUsagePairs"), pairs);
	CFDictionarySetValue(properties, CFSTR("Built-In"), kCFBooleanTrue);
	CFDictionarySetValue(properties, CFSTR("Transport"), CFSTR("SPI"));
	CFDictionarySetValue(properties, CFSTR("Manufacturer"), CFSTR("redwood"));
	CFDictionarySetValue(properties, CFSTR("Product"), name);
	CFDictionarySetValue(properties, CFSTR("VendorID"), zero);
	CFDictionarySetValue(properties, CFSTR("ProductID"), zero);
	if (display) {
		CFDictionarySetValue(properties, CFSTR("DisplayIntegrated"), kCFBooleanTrue);
		if (period_us > 0) {
			CFNumberRef interval = number(period_us);
			if (interval) {
				CFDictionarySetValue(properties, CFSTR("ReportInterval"), interval);
				CFRelease(interval);
			}
		}
	}
	/* the dictionary stays: it is what service_copy_property() answers from */
	for (int attempt = 1; attempt <= attempts; attempt++) {
		/* Refcons remain valid for late callbacks from a removed service. A
		 * wake from an earlier registration cannot acknowledge the next one. */
		struct service *made = &registrations[attempt-1];
		made->properties = properties;
		made->acknowledgement = acknowledgement;
		uint64_t begin = fx_time_us();
		service = IOHIDVirtualServiceClientCreateWithCallbacks(client, properties, &service_callbacks, NULL, made);
		if (service == NULL) {
			break;
		}
		if (acknowledgement) {
			dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC);
			while (!__atomic_load_n(&made->opened, __ATOMIC_ACQUIRE)) {
				if (dispatch_semaphore_wait(acknowledgement, deadline)) break;
			}
		} else {
			for (unsigned i = 0; i < 20 && !__atomic_load_n(&made->opened, __ATOMIC_ACQUIRE); ++i)
				usleep(100000);
		}
		if (__atomic_load_n(&made->opened, __ATOMIC_ACQUIRE)) {
			if (display) say("hakios: fuxi input: digitizer acknowledged attempt=%d begin=%llu end=%llu\n",
			    attempt, begin, fx_time_us());
			break;
		}
		say("hakios: input: the event server has not opened \"%s\" (attempt %d): making it again\n", product, attempt);
		IOHIDVirtualServiceClientRemove(service);
		CFRelease(service);
		service = NULL;
	}
	return service;
}

/* One frame of the touch screen: the hand, and under it every finger that is down or has just lifted. */
static bool
send_touch(IOHIDServiceClientRef screen, const struct hakios_touch *t)
{
	uint32_t change = t->type == HAKIOS_TOUCH_MOVE ? DIGITIZER_POSITION : DIGITIZER_RANGE | DIGITIZER_TOUCH;
	IOHIDEventRef hand, finger;
	bool any = false;
	unsigned f = t->finger;

	if (f >= MAX_FINGERS || (t->type != HAKIOS_TOUCH_DOWN && !fingers[f].touching)) {
		return false;
	}
	fingers[f].touching = t->type != HAKIOS_TOUCH_UP;
	fingers[f].x = t->x / 65535.0;
	fingers[f].y = t->y / 65535.0;
	if (t->type == HAKIOS_TOUCH_DOWN) {
		fingers[f].edge = fingers[f].x < EDGE_SIDE || fingers[f].x > 1 - EDGE_SIDE || fingers[f].y < EDGE_TOP ||
		    fingers[f].y > 1 - EDGE_BOTTOM;
	}
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		any |= fingers[i].touching;
	}

	hand = IOHIDEventCreateDigitizerEvent(NULL, t->time, DIGITIZER_HAND, 0, 0, change & ~DIGITIZER_RANGE, 0, fingers[f].x,
	    fingers[f].y, 0, 0, 0, 0, any, any, 0);
	IOHIDEventSetIntegerValue(hand, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
	IOHIDEventSetIntegerValue(hand, FIELD_IS_BUILT_IN, 1);
	for (unsigned i = 0; i < MAX_FINGERS; i++) {
		if (!fingers[i].touching && i != f) {
			continue;
		}
		finger = IOHIDEventCreateDigitizerFingerEvent(NULL, t->time, i + 1, i + 2,
		    (i == f ? change : 0) | (fingers[i].edge ? DIGITIZER_FROM_EDGE_TIP : 0), fingers[i].x, fingers[i].y, 0,
		    fingers[i].touching ? 1.0 : 0.0, 0, fingers[i].touching, fingers[i].touching, 0);
		IOHIDEventSetIntegerValue(finger, FIELD_DIGITIZER_DISPLAY_INTEGRATED, 1);
		IOHIDEventAppendEvent(hand, finger, 0);
		CFRelease(finger);
	}
	bool sent = IOHIDVirtualServiceClientDispatchEvent(screen, hand);
	CFRelease(hand);
	return sent;
}

/*
 * Whether the side button is held right now, for our code in SpringBoard (inject_sb.c,
 * lock_long_press()): kept as the state of a Darwin notification, 2 = held, 1 = released
 * (0, what a name nobody has set says, = not known), and set before the event is sent.
 */
static void
publish_lock_button(bool down)
{
	static int token = NOTIFY_TOKEN_INVALID;

	if (token == NOTIFY_TOKEN_INVALID && notify_register_check("com.hakios.button.lock", &token) != NOTIFY_STATUS_OK) {
		token = NOTIFY_TOKEN_INVALID;
		return;
	}
	notify_set_state(token, down ? 2 : 1);
}

static void
send_button(IOHIDServiceClientRef buttons, const struct hakios_touch *t)
{
	uint32_t usage = t->finger == HAKIOS_BUTTON_LOCK ? HID_USAGE_POWER : t->finger == HAKIOS_BUTTON_HOME ? HID_USAGE_MENU :
	    t->finger == HAKIOS_BUTTON_VOLUME_UP ? HID_USAGE_VOLUME_UP : t->finger == HAKIOS_BUTTON_VOLUME_DOWN ?
	    HID_USAGE_VOLUME_DOWN : 0;
	IOHIDEventRef event;

	if (usage == 0) {
		return;
	}
	if (t->finger == HAKIOS_BUTTON_LOCK) {
		publish_lock_button(t->type == HAKIOS_BUTTON_DOWN);
	}
	event = IOHIDEventCreateKeyboardEvent(NULL, t->time, HID_PAGE_CONSUMER, usage, t->type == HAKIOS_BUTTON_DOWN, 0);
	IOHIDEventSetIntegerValue(event, FIELD_IS_BUILT_IN, 1);
	IOHIDVirtualServiceClientDispatchEvent(buttons, event);
	CFRelease(event);
}

/*
 * Boot-arg touch_lat=1: a line for every touch sample, "tl: i TYPE posted US read US sent US" -- when
 * the kernel stamped it, when this thread had it, when the event system had the event -- in
 * microseconds of mach_absolute_time, the kernel's own time (tools/latency.py).
 * fuxi_scroll_trace=1 records only contact starts and ends to match the kernel's source-tagged boundaries.
 */
static bool touch_latency;
static bool touch_boundaries;
static bool upstream_trace;
static mach_timebase_info_data_t timebase;

static uint64_t
micros(uint64_t absolute)
{
	return absolute * timebase.numer / timebase.denom / 1000;
}

static void *
input_thread(__unused void *arg)
{
	static const int types[] = { HID_CLIENT_SIMPLE, HID_CLIENT_RATE_CONTROLLED };
	IOHIDEventSystemClientRef client = NULL;
	IOHIDServiceClientRef screen = NULL, buttons = NULL;
	struct hakios_touch batch[8];
	unsigned count = 0, waking = 0;         /* waking: the fingers whose touch went into waking the display */
	int period_us = 0;
	int device;

	if (coordinate_hid_start) say("hakios: fuxi input: worker entered at=%llu\n", fx_time_us());
	pthread_setname_np("redwood input");
	/* 提升触摸事件派发线程至实时交互优先级，避免滑动期间被后台任务抢占产生拖拽感 */
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
	{
		struct sched_param sp;
		memset(&sp, 0, sizeof(sp));
		sp.sched_priority = 47;
		int prc = pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
		say("hakios: input: redwood input thread promoted (USER_INTERACTIVE + SCHED_RR pri=47 rc=%d)\n", prc);
	}
	{
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
			touch_latency = strstr(arguments, "touch_lat=1") != NULL;
			touch_boundaries = strstr(arguments, "fuxi_scroll_trace=1") != NULL;
			upstream_trace = fuxi_upstream_trace_enabled(arguments);
			period_us = az_fuxi_touch_period(arguments);
		}
		mach_timebase_info(&timebase);
	}
	device = open(HAKIOS_TOUCH_DEVICE, O_RDONLY);
	if (device < 0) {
		say("hakios: input: %s: %s\n", HAKIOS_TOUCH_DEVICE, strerror(errno));
		publish_input_result(false);
		return NULL;
	}
	if (coordinate_hid_start) {
		/* The legacy three-second deadline also covers builds that skip backlight setup. */
		dispatch_semaphore_wait(hid_open_phase, dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC));
	} else {
		sleep(3);
	}
	for (unsigned i = 0; screen == NULL && i < sizeof(types) / sizeof(types[0]); i++) {
		/* this waits until the server (this very program) answers */
		client = IOHIDEventSystemClientCreateWithType(NULL, types[i], NULL);
		if (client == NULL) {
			say("hakios: input: no HID client of type %d\n", types[i]);
			continue;
		}
		IOHIDEventSystemClientScheduleWithDispatchQueue(client, dispatch_queue_create("redwood.input", NULL));
		screen = make_service(client, "HakiOS touch screen", HID_PAGE_DIGITIZER, HID_USAGE_TOUCH_SCREEN, true, period_us);
		if (screen == NULL) {
			say("hakios: input: a HID client of type %d may not create services\n", types[i]);
		}
	}
	publish_input_result(screen != NULL);
	if (screen != NULL) {
		buttons = make_service(client, "HakiOS buttons", HID_PAGE_CONSUMER, HID_USAGE_CONSUMER_CONTROL, false, 0);
	}
	say("hakios: input: touch screen service %p, buttons %p\n", (void *)screen, (void *)buttons);
	if (screen == NULL) {
		return NULL;
	}

	/* r449: 利用内核 hakios.input.c touch_read() 原生批量返回能力一次最多取 8 条触控记录，
	 * 单指 1 条仍零等待立刻返回，多指缩放/快滑显著消减 read() 系统调用税。 */
	for (;;) {
		ssize_t n = read(device, batch, sizeof(batch));
		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			break;
		}
		size_t recs = (size_t)n / sizeof(batch[0]);
		if (recs == 0) {
			break;
		}
		uint64_t read_at = mach_absolute_time();

		for (size_t r = 0; r < recs; r++) {
			struct hakios_touch t = batch[r];

			if (count++ < 4) {
				say("hakios: input: sample type %u finger %u at %u %u\n", t.type, t.finger, t.x, t.y);
			}
			if (t.type > HAKIOS_TOUCH_UP) {
				if (buttons != NULL) {
					send_button(buttons, &t);
				}
			} else if (t.type == HAKIOS_TOUCH_DOWN && (touch_mode & 0xff) == TOUCH_MODE_WAKE && buttons != NULL) {
				/*
				 * The display is off and a tap is to wake it. The lock button is what wakes it here:
				 * press it for the finger, and keep the rest of this touch to ourselves.
				 */
				struct hakios_touch press = { .time = t.time, .type = HAKIOS_BUTTON_DOWN, .finger = HAKIOS_BUTTON_LOCK };

				send_button(buttons, &press);
				press.type = HAKIOS_BUTTON_UP;
				send_button(buttons, &press);
				waking |= 1u << (t.finger & 31);
			} else if (waking & (1u << (t.finger & 31))) {
				if (t.type == HAKIOS_TOUCH_UP) {
					waking &= ~(1u << (t.finger & 31));
				}
			} else {
				bool sent = send_touch(screen, &t);
				if (upstream_trace && t.type == HAKIOS_TOUCH_MOVE) {
					const uint64_t posted = micros(t.time);

					if (fuxi_upstream_trace_window(posted)) {
						say("[DEBUG-fuxi-input] move posted=%llu read=%llu dispatch_end=%llu finger=%u dispatched=%u\n",
						    posted, micros(read_at), micros(mach_absolute_time()), t.finger, (unsigned)sent);
					}
				}
				if (sent && (touch_latency || (touch_boundaries && t.type != HAKIOS_TOUCH_MOVE))) {
					say("tl: i %u posted %llu read %llu sent %llu finger %u\n", t.type, micros(t.time), micros(read_at),
					    micros(mach_absolute_time()), t.finger);
				}
			}
		}
	}
	say("hakios: input: %s: %s\n", HAKIOS_TOUCH_DEVICE, strerror(errno));
	return NULL;
}

static void
input_start(bool fuxi)
{
	pthread_t thread;
	coordinate_hid_start = fuxi && configure_fuxi_backlight();
	pthread_attr_t attr;
	bool have_attr = coordinate_hid_start && pthread_attr_init(&attr) == 0;
	bool launch_qos = have_attr &&
	    pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0) == 0;
	/* This thread already selects this QoS inside input_thread. Give its
	 * first timeslice the same priority while backboardd waits for touch. */
	uint64_t start = coordinate_hid_start ? fx_time_us() : 0;
	int status = pthread_create(&thread, launch_qos ? &attr : NULL, input_thread, NULL);
	if (have_attr) pthread_attr_destroy(&attr);
	if (status != 0 && launch_qos) {
		launch_qos = false;
		status = pthread_create(&thread, NULL, input_thread, NULL);
	}
	if (coordinate_hid_start) {
		say("hakios: fuxi input: created begin=%llu end=%llu launch_qos=%d rc=%d\n",
		    start, fx_time_us(), launch_qos, status);
	}
	if (status == 0) {
		pthread_detach(thread);
	} else {
		publish_input_result(false);
	}
}

/* ---- containermanagerd ---------------------------------------------------------------------------- */

static BOOL
personas_are_supported(__unused id self, __unused SEL selector)
{
	return NO;
}

static void
container_manager_fixes(void)
{
	Class cls = objc_getClass("MCMUserIdentityCache");
	Method method = cls ? class_getClassMethod(cls, sel_registerName("personasAreSupported")) : NULL;
	IMP original = method ? method_getImplementation(method) : NULL;

	if (original == NULL || (uintptr_t)original != 0x1c3ea6298UL + slide) {
		say("hakios: +[MCMUserIdentityCache personasAreSupported]: found %#lx, not what was expected; left alone\n",
		    original ? (uintptr_t)original - slide : 0);
		return;
	}
	method_setImplementation(method, (IMP)personas_are_supported);
	say("hakios: container manager: no personas\n");
}

/* ---------------------------------------------------------------------------------------------- */

/*
 * An OpenGL ES implementation for CoreAnimation (src/eagl.c, Mesa behind it): loaded, it puts
 * itself behind EAGLContext, and the renderer the server then gets is the OpenGL ES one. That
 * is worth it where a GPU does the drawing, and only there: on the phone, when the kernel has
 * started the GPU and keeps it (boot-arg gpu=1), which the service HakiosGPU says (it is there
 * before the first program runs, or not at all). Everywhere else -- QEMU, a run without the
 * boot-arg, a phone without the GPU's firmware in the image, a GPU that did not start --
 * nothing is loaded, and CoreAnimation draws with its own software renderer as in an image
 * without the library.
 * Boot-arg gl=0: not even with a GPU; gl=1: also without one, by Mesa's software driver (slow;
 * for working on eagl.c in QEMU).
 */
static void
opengl_es(void)
{
	char arguments[1024] = "";
	size_t size = sizeof(arguments) - 1;
	const char *argument;
	io_service_t gpu;
	void *library;
	int wanted = -1, told = 0;

	if (access(HAKIOS_GL, R_OK) != 0) {
		return;                                 /* (an image built without it) */
	}
	if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0) {
		functions_said_yes(arguments);
		compile_shaders_said = strstr(arguments, "glcompile=1") != NULL;
		for (argument = arguments; (argument = strstr(argument, "gl=")) != NULL; argument += 3) {
			if (argument == arguments || argument[-1] == ' ') {
				wanted = argument[3] != '0';
				told = 1;
			}
		}
	}
	if (wanted < 0) {
		gpu = IOServiceGetMatchingService(0, IOServiceMatching("HakiosGPU"));
		wanted = gpu != 0;
		if (gpu != 0) {
			IOObjectRelease(gpu);
		}
	}
	if (!wanted) {
		say("hakios: %s: CoreAnimation keeps its software renderer\n", told ? "gl=0" : "no GPU to draw with");
		return;
	}
	if ((library = dlopen(HAKIOS_GL, RTLD_NOW)) == NULL) {
		say("hakios: %s: %s\n", HAKIOS_GL, dlerror());
		return;
	}
	gl_loaded = 1;
	gl_function_values = (void (*)(void *, unsigned, unsigned, size_t, size_t, const float *))dlsym(library,
	    "hakios_gl_function_values");
	gl_function_refused = (void (*)(unsigned))dlsym(library, "hakios_gl_function_refused");
}

/*
 * What CoreAnimation's Metal renderer looks for when it starts (CA::OGL::MetalContext asserts metallib_url != nil:
 * this image, made for the iPhone X, has no default.metallib in QuartzCore.framework, only default.pipelinelib).
 * Every NSBundle lookup of a "metallib" or "pipelinelib" resource in the window server is said, with what it found;
 * boot-arg ca_metallib=PATH answers a lookup of default.metallib that found nothing with PATH.
 */
static id (*orig_url_for)(id self, SEL selector, id name, id extension);
static id (*orig_url_for_in)(id self, SEL selector, id name, id extension, id subdirectory);
static const char *ca_metallib;
static unsigned lookups_said;

static const char *
utf8(id string)
{
	return string != NULL ? ((const char *(*)(id, SEL))objc_msgSend)(string, sel_registerName("UTF8String")) : "(nil)";
}

static id
metallib_answer(id self, id name, id extension, id found)
{
	const char *ext = extension != NULL ? utf8(extension) : "";

	if (strstr(ext, "metallib") == NULL && strstr(ext, "pipelinelib") == NULL) {
		return found;
	}
	if (lookups_said++ < 40) {
		id path = found != NULL ? ((id (*)(id, SEL))objc_msgSend)(found, sel_registerName("path")) : NULL;

		say("hakios: %s asks bundle %s for %s.%s: %s\n", getprogname(),
		    utf8(((id (*)(id, SEL))objc_msgSend)(self, sel_registerName("bundlePath"))), utf8(name), ext,
		    found != NULL ? utf8(path) : "nothing");
	}
	if (found == NULL && ca_metallib != NULL && name != NULL && strcmp(utf8(name), "default") == 0 &&
	    strcmp(ext, "metallib") == 0) {
		id text = ((id (*)(Class, SEL, const char *))objc_msgSend)(objc_getClass("NSString"),
		    sel_registerName("stringWithUTF8String:"), ca_metallib);

		return ((id (*)(Class, SEL, id))objc_msgSend)(objc_getClass("NSURL"), sel_registerName("fileURLWithPath:"), text);
	}
	return found;
}

static id
my_url_for(id self, SEL selector, id name, id extension)
{
	return metallib_answer(self, name, extension, orig_url_for(self, selector, name, extension));
}

static id
my_url_for_in(id self, SEL selector, id name, id extension, id subdirectory)
{
	return metallib_answer(self, name, extension, orig_url_for_in(self, selector, name, extension, subdirectory));
}

static void
watch_metallib_lookups(const char *arguments)
{
	static char path[256];
	const char *at = strstr(arguments, "ca_metallib=");
	Class bundle = objc_getClass("NSBundle");
	Method two, three;

	if (at != NULL) {
		size_t length = strcspn(at + 12, " ");

		if (length < sizeof(path)) {
			memcpy(path, at + 12, length);
			ca_metallib = path;
		}
	}
	if (bundle == NULL) {
		return;
	}
	if ((two = class_getInstanceMethod(bundle, sel_registerName("URLForResource:withExtension:"))) != NULL) {
		orig_url_for = (id (*)(id, SEL, id, id))method_setImplementation(two, (IMP)my_url_for);
	}
	if ((three = class_getInstanceMethod(bundle, sel_registerName("URLForResource:withExtension:subdirectory:"))) != NULL) {
		orig_url_for_in = (id (*)(id, SEL, id, id, id))method_setImplementation(three, (IMP)my_url_for_in);
	}
	say("hakios: metallib lookups in %s are said%s%s\n", getprogname(), ca_metallib ? "; default.metallib is " : "",
	    ca_metallib ? ca_metallib : "");
}

static BOOL (*orig_bs_set_property)(id self, SEL selector, id value, id key);

/* Both startup clients ask for the fixed panel's capabilities. Give each one
 * its own copy-method reference to the real server reply. A slot is NULL
 * before publication, a dictionary when ready, and kCFNull after first use. */
static id (*native_fx_client_copy)(id, SEL, id);
static id (*native_fx_server_copy)(id, SEL, id);
enum fx_startup_site { FX_NIGHT, FX_ADAPTATION, FX_SITE_COUNT };
static const char *const fx_site_names[FX_SITE_COUNT] = { "night", "adaptation" };
static CFTypeRef boot_fx_caps[FX_SITE_COUNT];
static int fx_fetch_started;

static uint64_t
fx_time_us(void)
{
	mach_timebase_info_data_t tb;
	if (mach_timebase_info(&tb) || !tb.denom) return 0;
	uint64_t t = mach_absolute_time();
	return (t / tb.denom * tb.numer + t % tb.denom * tb.numer / tb.denom) / 1000;
}

static void
prefetch_fx_caps(void *context)
{
	CFTypeRef value = (CFTypeRef)native_fx_server_copy((id)context, sel_registerName("copyPropertyForKey:"),
	    (id)CFSTR("SupportedColorFX"));
	CFDictionaryRef copy = NULL;
	if (value && CFGetTypeID(value) == CFDictionaryGetTypeID() &&
	    CFDictionaryContainsKey((CFDictionaryRef)value, CFSTR("SupportsNightMode")))
		copy = CFDictionaryCreateCopy(kCFAllocatorDefault, (CFDictionaryRef)value);
	if (value) CFRelease(value);
	if (copy) {
		for (unsigned i = 0; i < FX_SITE_COUNT; ++i) {
			CFTypeRef pending = NULL;
			CFTypeRef retained = CFRetain(copy);
			if (!__atomic_compare_exchange_n(&boot_fx_caps[i], &pending, retained, 0,
			    __ATOMIC_RELEASE, __ATOMIC_RELAXED))
				CFRelease(retained); /* this client already used the native path */
		}
		CFRelease(copy);
	}
	say("hakios: boot-colorfx provider us=%llu have=%d\n", fx_time_us(), copy != NULL);
	CFRelease(context);
}

/* Compare against the normal client after main-thread startup. Only capability
 * equality and timing are recorded; no settings values enter the console. */
struct fx_validation {
	id client;
	CFDictionaryRef expected;
	enum fx_startup_site site;
};

static void
verify_fx_caps(void *context)
{
	struct fx_validation *v = context;
	CFTypeRef value = (CFTypeRef)native_fx_client_copy(v->client, sel_registerName("copyPropertyForKey:"),
	    (id)CFSTR("SupportedColorFX"));
	say("hakios: boot-colorfx genuine_equal=%d us=%llu site=%s\n", value && CFEqual(value, v->expected),
	    fx_time_us(), fx_site_names[v->site]);
	if (value) CFRelease(value);
	CFRelease(v->expected);
	CFRelease((CFTypeRef)v->client);
	free(v);
}

static id
boot_fx_client_copy(id self, SEL selector, id key)
{
	uintptr_t lr = (uintptr_t)__builtin_return_address(0) & 0x0000ffffffffffffULL;
	enum fx_startup_site site;
	if (lr == slide + 0x1aefe8344UL) site = FX_NIGHT;
	else if (lr == slide + 0x1af00a16cUL) site = FX_ADAPTATION;
	else return native_fx_client_copy(self, selector, key);
	if (!pthread_main_np() || !key || !CFEqual((CFTypeRef)key, CFSTR("SupportedColorFX")))
		return native_fx_client_copy(self, selector, key);
	uint64_t begin = fx_time_us();
	CFTypeRef reply = __atomic_exchange_n(&boot_fx_caps[site], (CFTypeRef)kCFNull, __ATOMIC_ACQ_REL);
	if (reply == kCFNull) return native_fx_client_copy(self, selector, key);
	CFDictionaryRef caps = (CFDictionaryRef)reply;
	if (!caps) {
		id result = native_fx_client_copy(self, selector, key);
		say("hakios: boot-colorfx native us=%llu elapsed=%llu site=%s\n",
		    begin, fx_time_us()-begin, fx_site_names[site]);
		return result;
	}
	struct fx_validation *v = calloc(1, sizeof(*v));
	if (v) {
		v->site = site;
		v->client = (id)CFRetain((CFTypeRef)self);
		v->expected = (CFDictionaryRef)CFRetain(caps);
		dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC),
		    dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), v, verify_fx_caps);
	}
	say("hakios: boot-colorfx local us=%llu elapsed=%llu site=%s\n",
	    begin, fx_time_us()-begin, fx_site_names[site]);
	return (id)caps; /* copy method transfers the retained result */
}

static void
configure_fx_startup(Class server)
{
	SEL sel = sel_registerName("copyPropertyForKey:");
	Class client = objc_getClass("BrightnessSystemClient");
	Method sm = server ? class_getInstanceMethod(server, sel) : NULL;
	Method cm = client ? class_getInstanceMethod(client, sel) : NULL;
	if (!sm || !cm || !coordinate_hid_start ||
	    method_getNumberOfArguments(sm) != 3 || method_getNumberOfArguments(cm) != 3 ||
	    (uintptr_t)method_getImplementation(sm) != slide + 0x1af0b80d0UL ||
	    (uintptr_t)method_getImplementation(cm) != slide + 0x1aef9c70cUL) return;
	native_fx_server_copy = (id (*)(id,SEL,id))method_getImplementation(sm);
	native_fx_client_copy = (id (*)(id,SEL,id))method_getImplementation(cm);
	method_setImplementation(cm, (IMP)boot_fx_client_copy);
	say("hakios: boot-colorfx armed night+adaptation\n");
}

static int
parse_brightness_level(id value, id key)
{
	char kbuf[64] = "";
	double norm = -1.0;

	if (key == NULL || CFGetTypeID((CFTypeRef)key) != CFStringGetTypeID() ||
	    !CFStringGetCString((CFStringRef)key, kbuf, sizeof(kbuf), kCFStringEncodingUTF8)) {
		return -1;
	}
	if (strcmp(kbuf, "DisplayBrightness") != 0) {
		return -1;
	}
	if (value == NULL) {
		return -1;
	}
	if (CFGetTypeID((CFTypeRef)value) == CFDictionaryGetTypeID()) {
		value = (id)CFDictionaryGetValue((CFDictionaryRef)value, CFSTR("Brightness"));
	}
	if (value == NULL || CFGetTypeID((CFTypeRef)value) != CFNumberGetTypeID() ||
	    !CFNumberGetValue((CFNumberRef)value, kCFNumberDoubleType, &norm)) {
		return -1;
	}
	if (norm < 0.0) {
		norm = 0.0;
	} else if (norm > 1.0) {
		norm = 1.0;
	}
	return 4 + (int)(norm * 4091.0 + 0.5);
}

static BOOL
my_bs_set_property(id self, SEL selector, id value, id key)
{
	BOOL ok = orig_bs_set_property ? orig_bs_set_property(self, selector, value, key) : NO;
	int level = parse_brightness_level(value, key);
	if (native_fx_server_copy && !__atomic_exchange_n(&fx_fetch_started, 1, __ATOMIC_RELAXED)) {
		dispatch_async_f(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0),
		    (void *)CFRetain((CFTypeRef)self), prefetch_fx_caps);
	}

	if (level >= 4) {
		int err = sysctlbyname("kern.hakios.fuxi_brightness", NULL, NULL, &level, sizeof(level));

		say("hakios: DisplayBrightness -> %d (sysctl=%d)\n", level, err);
	}
	return ok;
}

static void
brightness_system_hook(void)
{
	Class cls = objc_getClass("BrightnessSystem");
	Method m;

	if (cls == NULL) {
		dlopen("/System/Library/PrivateFrameworks/CoreBrightness.framework/CoreBrightness", RTLD_LAZY);
		cls = objc_getClass("BrightnessSystem");
	}
	m = cls != NULL ? class_getInstanceMethod(cls, sel_registerName("setProperty:forKey:")) : NULL;
	if (m != NULL) {
		orig_bs_set_property = (BOOL (*)(id, SEL, id, id))method_setImplementation(m, (IMP)my_bs_set_property);
		configure_fx_startup(cls);
		say("hakios: BrightnessSystem setProperty:forKey: hooked\n");
	} else {
		say("hakios: BrightnessSystem setProperty:forKey: not found\n");
	}
}

/* ---- backboardd: boot-window level-2999 logo & fb_meter observation (20F66) ------------------- */

#define FUXI_METER_SLOTS 128u

struct fuxi_frame_meter_v1 {
	uint32_t version;
	uint32_t dark;
	uint64_t frames;
	uint64_t contacts;
	uint64_t darks;
	uint64_t vsync;
	uint64_t quiet;
	uint64_t done[FUXI_METER_SLOTS];
};

_Static_assert(sizeof(struct fuxi_frame_meter_v1) == 0x430, "fuxi_frame_meter_v1 size must be 1072");

static mach_timebase_info_data_t fx_obs_tb;

static uint64_t
fx_abstime_to_us(uint64_t t)
{
	if (!fx_obs_tb.denom && (mach_timebase_info(&fx_obs_tb) || !fx_obs_tb.denom)) return 0;
	return (t / fx_obs_tb.denom * fx_obs_tb.numer +
	    (t % fx_obs_tb.denom) * fx_obs_tb.numer / fx_obs_tb.denom) / 1000ULL;
}

static bool
fb_meter_read_v1(struct fuxi_frame_meter_v1 *out)
{
	for (unsigned attempt = 0; attempt < 4u; ++attempt) {
		size_t sz = sizeof(*out);
		memset(out, 0, sizeof(*out));
		if (sysctlbyname("kern.hakios.fb_meter", out, &sz, NULL, 0) == 0) {
			return sz == sizeof(*out) && out->version == 1u;
		}
		if (errno != EAGAIN) return false;
	}
	return false;
}

static void
fb_meter_log_point(const char *point, const struct fuxi_frame_meter_v1 *m, bool ok, uint64_t at_us)
{
	uint64_t last_us = 0;
	if (ok && m->frames > 0) {
		uint64_t idx = (m->frames - 1ULL) & (FUXI_METER_SLOTS - 1u);
		last_us = fx_abstime_to_us(m->done[idx]);
	}
	say("az-logo2999-meter: point=%s pid=%d ok=%d frames=%llu last_us=%llu dark=%u vsync=%llu quiet=%llu at=%llu\n",
	    point, (int)getpid(), ok ? 1 : 0, (unsigned long long)(ok ? m->frames : 0ULL),
	    (unsigned long long)last_us, ok ? m->dark : 0u,
	    (unsigned long long)(ok ? m->vsync : 0ULL),
	    (unsigned long long)(ok ? m->quiet : 0ULL),
	    (unsigned long long)at_us);
}

static void
fb_meter_sort_u64(uint64_t *arr, unsigned n)
{
	for (unsigned i = 1; i < n; ++i) {
		uint64_t key = arr[i];
		unsigned j = i;
		while (j > 0 && arr[j - 1] > key) {
			arr[j] = arr[j - 1];
			--j;
		}
		arr[j] = key;
	}
}

#define FUXI_METER_2S_MAX 320u

struct fb_meter_2s_state {
	uint64_t cleanup_end_us;
	uint64_t base_frames;
	uint64_t next_idx;
	uint64_t last_frames;
	uint64_t first_seq;
	uint64_t first_us;
	uint64_t ts[FUXI_METER_2S_MAX];
	unsigned n;
	int ovf;
	int any_ok;
};

static void
fb_meter_2s_collect(struct fb_meter_2s_state *st)
{
	struct fuxi_frame_meter_v1 m;
	if (!fb_meter_read_v1(&m)) return;
	st->any_ok = 1;
	st->last_frames = m.frames;
	if (m.frames <= st->next_idx) return;
	uint64_t oldest = (m.frames > FUXI_METER_SLOTS) ? (m.frames - FUXI_METER_SLOTS) : 0ULL;
	uint64_t start_idx = st->next_idx;
	if (oldest > start_idx) {
		st->ovf = 1;
		start_idx = oldest;
	}
	for (uint64_t idx = start_idx; idx < m.frames; ++idx) {
		uint64_t u = fx_abstime_to_us(m.done[idx & (FUXI_METER_SLOTS - 1u)]);
		if (u >= st->cleanup_end_us) {
			if (st->first_seq == 0) {
				st->first_seq = idx + 1ULL;
				st->first_us = u;
			}
			if (st->n < FUXI_METER_2S_MAX) {
				st->ts[st->n++] = u;
			} else {
				st->ovf = 1;
			}
		}
	}
	st->next_idx = m.frames;
}

static void
fb_meter_2s_finish(struct fb_meter_2s_state *st)
{
	uint64_t at_us = fx_time_us();
	fb_meter_2s_collect(st);
	if (!st->any_ok) {
		say("az-logo2999-meter: point=cleanup_2s pid=%d ok=0 base_frames=%llu frames=0 delta=0 first_seq=0 first_us=0 first_delay_us=0 at=%llu\n",
		    (int)getpid(), (unsigned long long)st->base_frames, (unsigned long long)at_us);
		free(st);
		return;
	}
	uint64_t delta = (st->last_frames >= st->base_frames) ? (st->last_frames - st->base_frames) : 0ULL;
	uint64_t first_delay = (st->first_us >= st->cleanup_end_us && st->first_seq > 0)
	    ? (st->first_us - st->cleanup_end_us) : 0ULL;
	say("az-logo2999-meter: point=cleanup_2s pid=%d ok=1 base_frames=%llu frames=%llu delta=%llu first_seq=%llu first_us=%llu first_delay_us=%llu at=%llu\n",
	    (int)getpid(), (unsigned long long)st->base_frames, (unsigned long long)st->last_frames,
	    (unsigned long long)delta, (unsigned long long)st->first_seq,
	    (unsigned long long)st->first_us, (unsigned long long)first_delay, (unsigned long long)at_us);

	uint64_t gaps[FUXI_METER_2S_MAX];
	unsigned ng = 0, gt16 = 0, gt33 = 0;
	for (unsigned i = 1; i < st->n; ++i) {
		uint64_t g = (st->ts[i] >= st->ts[i - 1]) ? (st->ts[i] - st->ts[i - 1]) : 0ULL;
		gaps[ng++] = g;
		if (g > 16667ULL) ++gt16;
		if (g > 33333ULL) ++gt33;
	}
	uint64_t g_min = 0, g_p50 = 0, g_p95 = 0, g_max = 0;
	if (ng > 0) {
		fb_meter_sort_u64(gaps, ng);
		g_min = gaps[0];
		g_p50 = gaps[ng / 2u];
		g_p95 = gaps[((ng - 1u) * 95u) / 100u];
		g_max = gaps[ng - 1u];
	}
	say("az-logo2999-meter: point=cleanup_2s_gaps pid=%d n=%u gaps=%u min=%llu p50=%llu p95=%llu max=%llu gt16ms=%u gt33ms=%u ovf=%d\n",
	    (int)getpid(), st->n, ng, (unsigned long long)g_min, (unsigned long long)g_p50,
	    (unsigned long long)g_p95, (unsigned long long)g_max, gt16, gt33, st->ovf);
	free(st);
}

static void
fb_meter_schedule_cleanup_2s(uint64_t cleanup_end_us, uint64_t base_frames)
{
	static int scheduled = 0;
	if (__atomic_exchange_n(&scheduled, 1, __ATOMIC_ACQ_REL) != 0) return;

	struct fb_meter_2s_state *st = (struct fb_meter_2s_state *)calloc(1, sizeof(*st));
	if (!st) return;
	st->cleanup_end_us = cleanup_end_us;
	st->base_frames = base_frames;
	st->next_idx = base_frames;

	/*
	 * At 120Hz, 2.0s can deliver up to 240 frames (> 128-slot ring buffer).
	 * Sample sequentially at +800ms, +1600ms, +2000ms (<= 96 frames per leg) on a low-priority
	 * utility queue so first_seq/first_us and all 2s frame intervals never overflow.
	 */
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 800LL * NSEC_PER_MSEC),
	    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		fb_meter_2s_collect(st);
		dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 800LL * NSEC_PER_MSEC),
		    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
			fb_meter_2s_collect(st);
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 400LL * NSEC_PER_MSEC),
			    dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
				fb_meter_2s_finish(st);
			});
		});
	});
}

static Method
backboardd_obs_method(Class cls, const char *name, uintptr_t offset, unsigned nargs, const char *types)
{
	Method m = cls ? class_getInstanceMethod(cls, sel_registerName(name)) : NULL;
	Dl_info info = {0};
	IMP imp = m ? method_getImplementation(m) : NULL;
	if (!imp || method_getNumberOfArguments(m) != nargs || !dladdr((void *)imp, &info) ||
	    !info.dli_fbase || !info.dli_fname || strcmp(info.dli_fname, "/usr/libexec/backboardd") ||
	    (uintptr_t)imp - (uintptr_t)info.dli_fbase != offset ||
	    !method_getTypeEncoding(m) || strcmp(method_getTypeEncoding(m), types)) return NULL;
	return m;
}

static float (*native_overlay_level)(id, SEL);
static BOOL (*native_overlay_present)(id, SEL, id);
static void (*native_overlay_dismiss)(id, SEL, id);
static void (*native_overlay_cleanup)(id, SEL);
static void (*native_bootui_acquire)(id, SEL, id, uint64_t, id);
static unsigned bootui_assert_logs;

typedef void (^bk_assert_cont_t)(id);

static inline bool
overlay_is_logo2999(id obj, float *out_level)
{
	if (!obj || !native_overlay_level) return false;
	float lvl = native_overlay_level(obj, sel_registerName("level"));
	if (out_level) *out_level = lvl;
	return lvl >= 2998.5f && lvl <= 2999.5f;
}

static BOOL
obs_overlay_present(id self, SEL cmd, id settings)
{
	float lvl = 0.0f;
	bool track = overlay_is_logo2999(self, &lvl);
	const char *cls_name = track ? object_getClassName(self) : NULL;
	uint64_t begin = track ? fx_time_us() : 0ULL;
	BOOL ret = native_overlay_present(self, cmd, settings);
	if (track) {
		uint64_t end = fx_time_us();
		say("az-logo2999: op=present pid=%d obj=%p cls=%s level=%.0f begin=%llu end=%llu\n",
		    (int)getpid(), (void *)self, cls_name ? cls_name : "?", (double)lvl,
		    (unsigned long long)begin, (unsigned long long)end);
	}
	return ret;
}

static void
obs_overlay_dismiss(id self, SEL cmd, id settings)
{
	float lvl = 0.0f;
	bool track = overlay_is_logo2999(self, &lvl);
	const char *cls_name = track ? object_getClassName(self) : NULL;
	uint64_t begin = track ? fx_time_us() : 0ULL;
	native_overlay_dismiss(self, cmd, settings);
	if (track) {
		uint64_t end = fx_time_us();
		say("az-logo2999: op=dismiss pid=%d obj=%p cls=%s level=%.0f begin=%llu end=%llu\n",
		    (int)getpid(), (void *)self, cls_name ? cls_name : "?", (double)lvl,
		    (unsigned long long)begin, (unsigned long long)end);
		struct fuxi_frame_meter_v1 m;
		bool ok = fb_meter_read_v1(&m);
		fb_meter_log_point("dismiss", &m, ok, end);
	}
}

static void
obs_overlay_cleanup(id self, SEL cmd)
{
	float lvl = 0.0f;
	bool track = overlay_is_logo2999(self, &lvl);
	const char *cls_name = track ? object_getClassName(self) : NULL;
	uint64_t begin = track ? fx_time_us() : 0ULL;
	native_overlay_cleanup(self, cmd);
	if (track) {
		uint64_t end = fx_time_us();
		say("az-logo2999: op=cleanup pid=%d obj=%p cls=%s level=%.0f begin=%llu end=%llu\n",
		    (int)getpid(), (void *)self, cls_name ? cls_name : "?", (double)lvl,
		    (unsigned long long)begin, (unsigned long long)end);
		struct fuxi_frame_meter_v1 m;
		bool ok = fb_meter_read_v1(&m);
		fb_meter_log_point("cleanup", &m, ok, end);
		fb_meter_schedule_cleanup_2s(end, ok ? m.frames : 0ULL);
	}
}

static void
obs_bootui_acquire(id self, SEL cmd, id reason, uint64_t gen, id continuation)
{
	unsigned seq = __atomic_add_fetch(&bootui_assert_logs, 1u, __ATOMIC_RELAXED);
	if (seq > 16u) {
		native_bootui_acquire(self, cmd, reason, gen, continuation);
		return;
	}
	uint64_t begin = fx_time_us();
	if (continuation != nil) {
		bk_assert_cont_t orig_cont = (bk_assert_cont_t)continuation;
		/*
		 * 20F66 backboardd _queue_acquireActivityAssertion... (0x85348) is ARC-compiled with
		 * compact strong-object block layout (0x300) and calls objc_retain (NOT Block_copy) on
		 * continuation. Promote wrapper to an NSMallocBlock before handoff, then release our ref.
		 */
		bk_assert_cont_t stack_wrapped = ^(id assertion) {
			uint64_t end = fx_time_us();
			say("az-bootui-assert: pid=%d gen=%llu begin=%llu end=%llu ok=%d\n",
			    (int)getpid(), (unsigned long long)gen, (unsigned long long)begin,
			    (unsigned long long)end, assertion != nil ? 1 : 0);
			orig_cont(assertion);
		};
		bk_assert_cont_t heap_wrapped = Block_copy(stack_wrapped);
		if (heap_wrapped != NULL) {
			native_bootui_acquire(self, cmd, reason, gen, (id)heap_wrapped);
			Block_release(heap_wrapped);
		} else {
			native_bootui_acquire(self, cmd, reason, gen, continuation);
		}
	} else {
		native_bootui_acquire(self, cmd, reason, gen, nil);
		uint64_t end = fx_time_us();
		say("az-bootui-assert: pid=%d gen=%llu begin=%llu end=%llu ok=-1\n",
		    (int)getpid(), (unsigned long long)gen, (unsigned long long)begin,
		    (unsigned long long)end);
	}
}

static void
install_backboardd_boot_obs(void)
{
	if (access("/redwood/etc/az_boot_profile", F_OK) != 0) return;
	(void)mach_timebase_info(&fx_obs_tb);

	unsigned mask = 0;
	Class overlay_cls = objc_getClass("BKDisplayRenderOverlay");
	Class bootui_overlay_cls = objc_getClass("BKDisplayBootUIRenderOverlay");
	Class presenter_cls = objc_getClass("BKBootUIPresenter");

	Method m_level = backboardd_obs_method(overlay_cls, "level", 0x26308UL, 2u, "f16@0:8");
	if (m_level) {
		native_overlay_level = (float (*)(id, SEL))method_getImplementation(m_level);
		mask |= (1u << 0);

		Method m_present = backboardd_obs_method(overlay_cls, "presentWithAnimationSettings:", 0x25be0UL, 3u, "B24@0:8@16");
		if (m_present) {
			native_overlay_present = (BOOL (*)(id, SEL, id))method_setImplementation(m_present, (IMP)obs_overlay_present);
			mask |= (1u << 1);
		}
		Method m_dismiss = backboardd_obs_method(overlay_cls, "dismissWithAnimationSettings:", 0x25f90UL, 3u, "v24@0:8@16");
		if (m_dismiss) {
			native_overlay_dismiss = (void (*)(id, SEL, id))method_setImplementation(m_dismiss, (IMP)obs_overlay_dismiss);
			mask |= (1u << 2);
		}
		Method m_cleanup = backboardd_obs_method(bootui_overlay_cls, "_cleanup", 0x149d0UL, 2u, "v16@0:8");
		if (m_cleanup) {
			native_overlay_cleanup = (void (*)(id, SEL))method_setImplementation(m_cleanup, (IMP)obs_overlay_cleanup);
			mask |= (1u << 3);
		}
	}

	Method m_acq = backboardd_obs_method(presenter_cls,
	    "_queue_acquireActivityAssertionForReason:generation:continuation:", 0x85348UL, 5u, "v40@0:8@16Q24@?32");
	if (m_acq) {
		native_bootui_acquire = (void (*)(id, SEL, id, uint64_t, id))method_setImplementation(m_acq, (IMP)obs_bootui_acquire);
		mask |= (1u << 4);
	}

	say("az-logo2999: armed=0x%x pid=%d at=%llu\n", mask, (int)getpid(), (unsigned long long)fx_time_us());
}

__attribute__((constructor))
static void
hakios_init(void)
{
	const char *name = getprogname();
	size_t length = 0;
	const void *cache = _dyld_get_shared_cache_range(&length);

	if (name == NULL || cache == NULL) {
		return;
	}
	slide = (uintptr_t)cache - CACHE_BASE;
	if (strcmp(name, "backboardd") == 0) {
		char arguments[1024] = "";
		size_t size = sizeof(arguments) - 1;

		/*
		 * Boot-arg ca_vbl=1: CoreAnimation's frame clock from the display driver's refresh
		 * notifications. QuartzCore takes them (IOMobileFramebufferEnableVSyncNotifications) only on
		 * the phones with an A7 to A10, or when CA_FORCE_TIMER is in the environment
		 * (CADeviceUseVBL()); on the iPhone X it runs a timer of its own instead (CADisplayTimer),
		 * whose phase it would set from the frame timings of a display driver this one is not.
		 */
		if (sysctlbyname("kern.bootargs", arguments, &size, NULL, 0) == 0 && strstr(arguments, "ca_vbl=1") != NULL) {
			setenv("CA_FORCE_TIMER", "1", 1);
			say("hakios: ca_vbl=1: CoreAnimation is to take the display driver's refresh notifications\n");
		}
		/*
		 * Boot-arg caenv=NAME=VALUE (as many as wanted): into the window server's environment, for
		 * CoreAnimation's own switches (CA_LOG_TRIPLE_BUFFERING=1, CA_FORCE_DOUBLE_BUFFERING=1 ...).
		 */
		for (const char *argument = arguments; (argument = strstr(argument, "caenv=")) != NULL; argument += 6) {
			char setting[128];
			size_t length = strcspn(argument + 6, " ");
			char *equals;

			if ((argument != arguments && argument[-1] != ' ') || length == 0 || length >= sizeof(setting)) {
				continue;
			}
			memcpy(setting, argument + 6, length);
			setting[length] = 0;
			if ((equals = strchr(setting, '=')) != NULL) {
				*equals = 0;
				/* a fraction is written 0p25: the boot-arguments lose what follows a "." of a number (0.008 came as 0) */
				for (char *point = equals + 1; *point != 0; point++) {
					if (*point == 'p' && point > equals + 1 && point[-1] >= '0' && point[-1] <= '9' && point[1] >= '0' && point[1] <= '9') {
						*point = '.';
						break;
					}
				}
				setenv(setting, equals + 1, 1);
				say("hakios: caenv: %s=%s for the window server\n", setting, equals + 1);
			}
		}
		if (strstr(arguments, "metal_watch=1") != NULL || strstr(arguments, "ca_metallib=") != NULL) {
			watch_metallib_lookups(arguments);
		}
		opengl_es();
		window_server_fixes();
		input_start(strstr(arguments, "fuxi_touch=2") != NULL);
		brightness_system_hook();
		install_backboardd_boot_obs();
	} else if (strncmp(name, "containermanagerd", 17) == 0) {
		container_manager_fixes();
	}
}
