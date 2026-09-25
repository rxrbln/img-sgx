/*
 * usse_ir.c - shared IR helpers, text form and validation for the SGX535 USSE compiler
 *
 * Copyright (C) 2026 Rene Rebe <rene@exactco.de>
 *
 * SPDX-License-Identifier: MIT
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "usse_ir.h"

/* Every shader must come from uir_shader_new() or uir_parse(): uir_shader_free()
 * recovers this prefix from the public pointer. */
struct uir_priv {
	char **strs;
	size_t nstrs, strs_cap;
	struct uir_shader pub;
};

static struct uir_priv *priv_of(struct uir_shader *s)
{
	return (struct uir_priv *)((char *)s - offsetof(struct uir_priv, pub));
}

/* --- tables ----------------------------------------------------------- */

static const char *const op_name[UIR_OP_COUNT] = {
	"nop", "mov", "add", "sub", "mul", "mad", "min", "max", "frc", "floor",
	"rcp", "rsq", "log2", "exp2", "sqrt", "dp3", "dp4", "cross", "nrm",
	"slt", "sge", "seq", "sne", "cmp", "tex", "texproj", "texlod", "kill",
	"emit", "br", "brc", "label", "ret", "ddx", "ddy", "face",
	"texbias",
	"iadd", "imul", "umad", "ineg", "iabs", "issg",
	"and", "or", "xor", "not", "shl", "ishr", "ushr",
	"imin", "imax", "umin", "umax",
	"islt", "isge", "uslt", "usge", "useq", "usne",
	"udiv", "umod", "idiv", "imod",
	"i2f", "u2f", "f2i", "f2u",
	"fslt", "fsge", "fseq", "fsne", "ucmp", "txf", "txq"
};

static const unsigned char op_nsrc[UIR_OP_COUNT] = {
	0, 1, 2, 2, 2, 3, 2, 2, 1, 1,
	1, 1, 1, 1, 1, 2, 2, 2, 1,
	2, 2, 2, 2, 3, 2, 2, 3, 1,
	0, 0, 1, 0, 0,
	1, 1,				/* ddx, ddy */
	0,				/* face */
	3,				/* texbias */
	2, 2, 3, 1, 1, 1,		/* iadd imul umad ineg iabs issg */
	2, 2, 2, 1, 2, 2, 2,		/* and or xor not shl ishr ushr */
	2, 2, 2, 2,			/* imin imax umin umax */
	2, 2, 2, 2, 2, 2,		/* islt isge uslt usge useq usne */
	2, 2, 2, 2,			/* udiv umod idiv imod */
	1, 1, 1, 1,			/* i2f u2f f2i f2u */
	2, 2, 2, 2, 3,			/* fslt fsge fseq fsne ucmp */
	2, 2				/* txf txq */
};

static const char *const type_name[] = { "f32", "i32", "i16", "i8", "i10" };
static const char *const cls_name[] = {
	"virt", "in", "uniform", "out", "imm", "texcoord", "sampler"
};
static const char *const cls_pfx[] = { "v", "in", "u", "o", "", "tc", "s" };

static int op_has_dst(enum uir_op op)
{
	switch (op) {
	case UIR_NOP: case UIR_KILL: case UIR_EMIT:
	case UIR_BR: case UIR_BRC: case UIR_LABEL: case UIR_RET:
		return 0;
	default:
		return 1;
	}
}

static int op_is_tex(enum uir_op op)
{
	return op == UIR_TEX || op == UIR_TEXPROJ || op == UIR_TEXLOD ||
	       op == UIR_TEXBIAS || op == UIR_TXF || op == UIR_TXQ;
}

static const char *op_str(enum uir_op op)
{
	return ((int)op >= 0 && op < UIR_OP_COUNT) ? op_name[op] : "nop";
}

static const char *type_str(enum uir_type t)
{
	return ((int)t >= 0 && t <= UIR_I10) ? type_name[t] : "f32";
}

static int cls_ok(enum uir_regclass c)
{
	return (int)c >= 0 && c <= UIR_REG_SAMPLER;
}

static void set_err(char *err, size_t errn, const char *fmt, ...)
{
	va_list ap;

	if (!err || !errn)
		return;
	va_start(ap, fmt);
	vsnprintf(err, errn, fmt, ap);
	va_end(ap);
}

/* --- allocation ------------------------------------------------------- */

static char *str_dup_n(const char *s, size_t n)
{
	char *d = malloc(n + 1);

	if (!d)
		return NULL;
	memcpy(d, s, n);
	d[n] = '\0';
	return d;
}

static int priv_own(struct uir_shader *s, char *str)
{
	struct uir_priv *p = priv_of(s);

	if (p->nstrs == p->strs_cap) {
		size_t nc = p->strs_cap ? p->strs_cap * 2 : 8;
		char **n = realloc(p->strs, nc * sizeof *n);

		if (!n)
			return -1;
		p->strs = n;
		p->strs_cap = nc;
	}
	p->strs[p->nstrs++] = str;
	return 0;
}

static char *priv_dup(struct uir_shader *s, const char *b, size_t n)
{
	char *d = str_dup_n(b, n);

	if (!d)
		return NULL;
	if (priv_own(s, d) < 0) {
		free(d);
		return NULL;
	}
	return d;
}

struct uir_shader *uir_shader_new(enum uir_stage stage)
{
	struct uir_priv *p = calloc(1, sizeof *p);

	if (!p)
		return NULL;
	p->pub.stage = stage;
	return &p->pub;
}

void uir_shader_free(struct uir_shader *s)
{
	struct uir_priv *p;
	size_t i;

	if (!s)
		return;
	p = priv_of(s);
	for (i = 0; i < p->nstrs; i++)
		free(p->strs[i]);
	free(p->strs);
	free(s->insns);
	free(s->bindings);
	free(p);
}

static int insns_reserve(struct uir_shader *s, size_t need)
{
	size_t nc = s->insns_cap ? s->insns_cap : 16;
	struct uir_insn *n;

	if (need <= s->insns_cap)
		return 0;
	while (nc < need)
		nc *= 2;
	n = realloc(s->insns, nc * sizeof *n);
	if (!n)
		return -1;
	s->insns = n;
	s->insns_cap = nc;
	return 0;
}

static int bindings_reserve(struct uir_shader *s, size_t need)
{
	size_t nc = s->bindings_cap ? s->bindings_cap : 8;
	struct uir_binding *n;

	if (need <= s->bindings_cap)
		return 0;
	while (nc < need)
		nc *= 2;
	n = realloc(s->bindings, nc * sizeof *n);
	if (!n)
		return -1;
	s->bindings = n;
	s->bindings_cap = nc;
	return 0;
}

struct uir_insn *uir_emit(struct uir_shader *s, enum uir_op op)
{
	struct uir_insn *in;
	int i;

	if (!s || insns_reserve(s, s->ninsns + 1) < 0)
		return NULL;
	in = &s->insns[s->ninsns++];
	memset(in, 0, sizeof *in);
	in->op = op;
	in->writemask = 0xf;
	in->dst.swizzle = UIR_SWZ_XYZW;
	for (i = 0; i < UIR_MAX_SRC; i++)
		in->src[i].swizzle = UIR_SWZ_XYZW;
	return in;
}

uint32_t uir_alloc_virt(struct uir_shader *s)
{
	return s ? s->nvirt++ : 0;
}

uint32_t uir_alloc_label(struct uir_shader *s)
{
	return s ? s->next_label++ : 0;
}

int uir_add_binding(struct uir_shader *s, const struct uir_binding *b)
{
	if (!s || !b || bindings_reserve(s, s->nbindings + 1) < 0)
		return -1;
	s->bindings[s->nbindings++] = *b;
	return 0;
}

/* --- reference builders ----------------------------------------------- */

struct uir_ref uir_reg(enum uir_regclass cls, uint32_t index)
{
	struct uir_ref r;

	memset(&r, 0, sizeof r);
	r.cls = cls;
	r.index = index;
	r.swizzle = UIR_SWZ_XYZW;
	return r;
}

struct uir_ref uir_imm4(float x, float y, float z, float w)
{
	struct uir_ref r = uir_reg(UIR_REG_IMM, 0);

	r.imm[0] = x;
	r.imm[1] = y;
	r.imm[2] = z;
	r.imm[3] = w;
	return r;
}

struct uir_ref uir_imm1(float v)
{
	return uir_imm4(v, v, v, v);
}

struct uir_ref uir_swz(struct uir_ref r, uint8_t swizzle)
{
	r.swizzle = swizzle;
	return r;
}

/* toggles, so uir_neg(uir_neg(r)) is r */
struct uir_ref uir_neg(struct uir_ref r)
{
	r.negate = (uint8_t)!r.negate;
	return r;
}

/* --- text output ------------------------------------------------------ */

struct obuf {
	char *buf;
	size_t cap, len;
};

static void ob_putc(struct obuf *o, char c)
{
	if (o->buf && o->len + 1 < o->cap)
		o->buf[o->len] = c;
	o->len++;
}

static void ob_puts(struct obuf *o, const char *s)
{
	for (; *s; s++)
		ob_putc(o, *s);
}

static void ob_printf(struct obuf *o, const char *fmt, ...)
{
	char tmp[128];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(tmp, sizeof tmp, fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if ((size_t)n >= sizeof tmp) {
		o->len += (size_t)n;
		return;
	}
	ob_puts(o, tmp);
}

static void ob_finish(struct obuf *o)
{
	if (o->buf && o->cap)
		o->buf[o->len < o->cap ? o->len : o->cap - 1] = '\0';
}

static void ob_quoted(struct obuf *o, const char *s)
{
	ob_putc(o, '"');
	for (; *s; s++) {
		if (*s == '\\' || *s == '"')
			ob_putc(o, '\\');
		ob_putc(o, *s);
	}
	ob_putc(o, '"');
}

static void ob_comment(struct obuf *o, const char *s)
{
	ob_puts(o, " ; ");
	for (; *s; s++)
		ob_putc(o, *s == '\n' ? ' ' : *s);
}

/* Whether an immediate's lanes survive the float text form unchanged. */
static int imm_prints_as_float(const struct uir_ref *r)
{
	int i;

	for (i = 0; i < 4; i++) {
		uint32_t e = (r->immu[i] >> 23) & 0xffu;

		if (e == 0xffu || (e == 0u && (r->immu[i] & 0x7fffffu)))
			return 0;
	}
	return 1;
}

static void print_ref(struct obuf *o, const struct uir_ref *r, int int_imm)
{
	int i;

	if (r->negate)
		ob_putc(o, '-');
	if (r->absolute)
		ob_putc(o, '|');
	if (r->cls == UIR_REG_IMM && (int_imm || !imm_prints_as_float(r))) {
		ob_puts(o, "#i(");
		for (i = 0; i < 4; i++) {
			if (i)
				ob_putc(o, ',');
			ob_printf(o, "0x%08lx", (unsigned long)r->immu[i]);
		}
		ob_putc(o, ')');
	} else if (r->cls == UIR_REG_IMM) {
		ob_puts(o, "#(");
		for (i = 0; i < 4; i++) {
			if (i)
				ob_putc(o, ',');
			ob_printf(o, "%.9g", r->imm[i]);
		}
		ob_putc(o, ')');
	} else {
		ob_printf(o, "%s%lu", cls_ok(r->cls) ? cls_pfx[r->cls] : "v",
			  (unsigned long)r->index);
	}
	if (r->absolute)
		ob_putc(o, '|');
	if (r->swizzle != UIR_SWZ_XYZW) {
		ob_putc(o, '.');
		for (i = 0; i < 4; i++)
			ob_putc(o, "xyzw"[(r->swizzle >> (2 * i)) & 3]);
	}
}

static void print_insn(struct obuf *o, const struct uir_insn *in)
{
	unsigned i, n;
	int hd;

	if (in->op == UIR_LABEL) {
		ob_printf(o, "label %lu:", (unsigned long)in->label_id);
		if (in->comment)
			ob_comment(o, in->comment);
		ob_putc(o, '\n');
		return;
	}

	hd = op_has_dst(in->op);
	ob_printf(o, "  %s.%s", op_str(in->op), type_str(in->type));
	if (in->saturate)
		ob_puts(o, ".sat");
	if (hd && in->writemask != 0xf) {
		ob_putc(o, '.');
		if (!in->writemask) {
			ob_puts(o, "none");
		} else {
			for (i = 0; i < 4; i++)
				if (in->writemask & (1u << i))
					ob_putc(o, "xyzw"[i]);
		}
	}
	if (hd) {
		ob_putc(o, ' ');
		print_ref(o, &in->dst, 0);
	}
	n = in->nsrc < UIR_MAX_SRC ? in->nsrc : UIR_MAX_SRC;
	for (i = 0; i < n; i++) {
		ob_puts(o, (i || hd) ? ", " : " ");
		print_ref(o, &in->src[i], uir_op_int_src(in->op));
	}
	if (in->op == UIR_BR || in->op == UIR_BRC) {
		ob_puts(o, (hd || n) ? ", " : " ");
		ob_printf(o, "@%lu", (unsigned long)in->branch_target);
	}
	if (in->comment)
		ob_comment(o, in->comment);
	ob_putc(o, '\n');
}

int uir_print(const struct uir_shader *s, char *buf, size_t n)
{
	struct obuf o;
	size_t i;

	o.buf = buf;
	o.cap = n;
	o.len = 0;
	if (!s) {
		ob_finish(&o);
		return 0;
	}

	ob_puts(&o, "# usse-ir 1\n");
	ob_printf(&o, "stage %s\n",
		  s->stage == UIR_STAGE_FRAGMENT ? "fragment" : "vertex");
	if (s->uses_kill)
		ob_puts(&o, "kill 1\n");
	ob_printf(&o, "virt %lu\n", (unsigned long)s->nvirt);
	ob_printf(&o, "labels %lu\n", (unsigned long)s->next_label);

	for (i = 0; i < s->nbindings; i++) {
		const struct uir_binding *b = &s->bindings[i];

		ob_printf(&o, "bind %s %lu slot %lu comp %u",
			  cls_ok(b->cls) ? cls_name[b->cls] : "virt",
			  (unsigned long)b->index, (unsigned long)b->slot,
			  (unsigned)b->components);
		if (b->name) {
			ob_puts(&o, " name ");
			ob_quoted(&o, b->name);
		}
		ob_putc(&o, '\n');
	}

	for (i = 0; i < s->ninsns; i++)
		print_insn(&o, &s->insns[i]);

	ob_finish(&o);
	return (int)o.len;
}

/* --- text input ------------------------------------------------------- */

static int is_ws(char c)
{
	return c == ' ' || c == '\t' || c == '\r';
}

static const char *skip_ws(const char *p, const char *e)
{
	while (p < e && is_ws(*p))
		p++;
	return p;
}

static const char *next_tok(const char *p, const char *e,
			    const char **tb, size_t *tl)
{
	p = skip_ws(p, e);
	*tb = p;
	while (p < e && !is_ws(*p))
		p++;
	*tl = (size_t)(p - *tb);
	return p;
}

static int tok_is(const char *b, size_t n, const char *s)
{
	return strlen(s) == n && memcmp(b, s, n) == 0;
}

static int tok_u32(const char *b, size_t n, uint32_t *out)
{
	uint32_t v = 0;
	size_t i;

	if (!n)
		return -1;
	for (i = 0; i < n; i++) {
		if (b[i] < '0' || b[i] > '9')
			return -1;
		v = v * 10 + (uint32_t)(b[i] - '0');
	}
	*out = v;
	return 0;
}

static const char *scan_u32(const char *p, const char *e, uint32_t *out)
{
	uint32_t v = 0;
	int n = 0;

	while (p < e && *p >= '0' && *p <= '9') {
		v = v * 10 + (uint32_t)(*p - '0');
		p++;
		n++;
	}
	if (!n)
		return NULL;
	*out = v;
	return p;
}

static int swz_index(char c)
{
	switch (c) {
	case 'x': return 0;
	case 'y': return 1;
	case 'z': return 2;
	case 'w': return 3;
	default:  return -1;
	}
}

static int mask_parse(const char *b, size_t n, uint8_t *out)
{
	uint8_t m = 0;
	size_t i;

	if (!n || n > 4)
		return -1;
	for (i = 0; i < n; i++) {
		int c = swz_index(b[i]);

		if (c < 0)
			return -1;
		m |= (uint8_t)(1 << c);
	}
	*out = m;
	return 0;
}

static int op_lookup(const char *b, size_t n)
{
	int i;

	for (i = 0; i < UIR_OP_COUNT; i++)
		if (tok_is(b, n, op_name[i]))
			return i;
	return -1;
}

static int type_lookup(const char *b, size_t n)
{
	int i;

	for (i = 0; i <= UIR_I10; i++)
		if (tok_is(b, n, type_name[i]))
			return i;
	return -1;
}

static int cls_lookup(const char *b, size_t n)
{
	int i;

	for (i = 0; i <= UIR_REG_SAMPLER; i++)
		if (tok_is(b, n, cls_name[i]))
			return i;
	return -1;
}

static int perr(char *err, size_t errn, int line, const char *msg)
{
	set_err(err, errn, "line %d: %s", line, msg);
	return -1;
}

static const char *line_end(const char *p)
{
	while (*p && *p != '\n')
		p++;
	return p;
}

static const char *parse_ref(const char *p, const char *e, struct uir_ref *r)
{
	static const struct {
		const char *pfx;
		enum uir_regclass cls;
	} pfx_tab[] = {
		{ "tc", UIR_REG_TEXCOORD }, { "in", UIR_REG_IN },
		{ "v", UIR_REG_VIRT }, { "u", UIR_REG_UNIFORM },
		{ "o", UIR_REG_OUT }, { "s", UIR_REG_SAMPLER }
	};
	size_t k;
	int i;

	*r = uir_reg(UIR_REG_VIRT, 0);
	if (p < e && *p == '-') {
		r->negate = 1;
		p = skip_ws(p + 1, e);
	}
	if (p < e && *p == '|') {
		r->absolute = 1;
		p = skip_ws(p + 1, e);
	}

	if (p < e && *p == '#') {
		int bits = 0;

		if (++p < e && *p == 'i') {
			bits = 1;
			p++;
		}
		if (p >= e || *p++ != '(')
			return NULL;
		r->cls = UIR_REG_IMM;
		for (i = 0; i < 4; i++) {
			char *end;

			p = skip_ws(p, e);
			if (bits)
				r->immu[i] = (uint32_t)strtoul(p, &end, 0);
			else
				r->imm[i] = strtof(p, &end);
			if (end == p || end > e)
				return NULL;
			p = skip_ws(end, e);
			if (i < 3) {
				if (p >= e || *p != ',')
					return NULL;
				p = skip_ws(p + 1, e);
			}
		}
		if (p >= e || *p != ')')
			return NULL;
		p++;
	} else {
		for (k = 0; k < sizeof pfx_tab / sizeof pfx_tab[0]; k++) {
			size_t l = strlen(pfx_tab[k].pfx);

			if ((size_t)(e - p) < l || memcmp(p, pfx_tab[k].pfx, l))
				continue;
			r->cls = pfx_tab[k].cls;
			p = scan_u32(p + l, e, &r->index);
			break;
		}
		if (k == sizeof pfx_tab / sizeof pfx_tab[0] || !p)
			return NULL;
	}

	if (r->absolute) {
		if (p >= e || *p != '|')
			return NULL;
		p++;
	}
	if (p < e && *p == '.') {
		uint8_t sw = 0;
		int n = 0, last = 0;

		p++;
		while (p < e && n < 4) {
			int c = swz_index(*p);

			if (c < 0)
				break;
			last = c;
			sw |= (uint8_t)(c << (2 * n));
			n++;
			p++;
		}
		if (!n)
			return NULL;
		/* a short swizzle replicates its last channel */
		for (; n < 4; n++)
			sw |= (uint8_t)(last << (2 * n));
		r->swizzle = sw;
	}
	return p;
}

static int parse_binding(struct uir_shader *s, const char *p, const char *e,
			 int line, char *err, size_t errn)
{
	struct uir_binding b;
	const char *tb;
	size_t tl;
	uint32_t v;
	int c;

	memset(&b, 0, sizeof b);
	p = next_tok(p, e, &tb, &tl);
	c = cls_lookup(tb, tl);
	if (c < 0)
		return perr(err, errn, line, "unknown register class in bind");
	b.cls = (enum uir_regclass)c;

	p = next_tok(p, e, &tb, &tl);
	if (tok_u32(tb, tl, &b.index) < 0)
		return perr(err, errn, line, "bad bind index");
	p = next_tok(p, e, &tb, &tl);
	if (!tok_is(tb, tl, "slot"))
		return perr(err, errn, line, "expected slot in bind");
	p = next_tok(p, e, &tb, &tl);
	if (tok_u32(tb, tl, &b.slot) < 0)
		return perr(err, errn, line, "bad bind slot");
	p = next_tok(p, e, &tb, &tl);
	if (!tok_is(tb, tl, "comp"))
		return perr(err, errn, line, "expected comp in bind");
	p = next_tok(p, e, &tb, &tl);
	if (tok_u32(tb, tl, &v) < 0)
		return perr(err, errn, line, "bad bind comp");
	b.components = (uint8_t)v;

	p = next_tok(p, e, &tb, &tl);
	if (tl) {
		char *name;
		size_t n = 0;

		if (!tok_is(tb, tl, "name"))
			return perr(err, errn, line, "expected name in bind");
		p = skip_ws(tb + tl, e);
		if (p >= e || *p != '"')
			return perr(err, errn, line, "expected quoted name");
		p++;
		name = malloc((size_t)(e - p) + 1);
		if (!name)
			return perr(err, errn, line, "out of memory");
		while (p < e && *p != '"') {
			if (*p == '\\' && p + 1 < e)
				p++;
			name[n++] = *p++;
		}
		if (p >= e) {
			free(name);
			return perr(err, errn, line, "unterminated name");
		}
		name[n] = '\0';
		if (priv_own(s, name) < 0) {
			free(name);
			return perr(err, errn, line, "out of memory");
		}
		b.name = name;
	}

	if (uir_add_binding(s, &b) < 0)
		return perr(err, errn, line, "out of memory");
	return 0;
}

static int parse_insn(struct uir_shader *s, const char *tb, size_t tl,
		      const char *p, const char *e, int line,
		      char *err, size_t errn)
{
	struct uir_ref refs[UIR_MAX_SRC + 1];
	const char *semi = NULL, *q, *opend;
	struct uir_insn *in;
	uint32_t target = 0;
	size_t i, ml, nrefs = 0;
	int op, have_type = 0, have_target = 0;

	for (q = p; q < e; q++)
		if (*q == ';') {
			semi = q;
			break;
		}
	opend = semi ? semi : e;

	if (tok_is(tb, tl, "label")) {
		uint32_t id;
		const char *lb;
		size_t ll;

		next_tok(p, opend, &lb, &ll);
		if (ll < 2 || lb[ll - 1] != ':' || tok_u32(lb, ll - 1, &id) < 0)
			return perr(err, errn, line, "bad label");
		in = uir_emit(s, UIR_LABEL);
		if (!in)
			return perr(err, errn, line, "out of memory");
		in->label_id = id;
		goto comment;
	}

	ml = 0;
	while (ml < tl && tb[ml] != '.')
		ml++;
	op = op_lookup(tb, ml);
	if (op < 0)
		return perr(err, errn, line, "unknown mnemonic");

	in = uir_emit(s, (enum uir_op)op);
	if (!in)
		return perr(err, errn, line, "out of memory");

	i = ml;
	while (i < tl) {
		const char *pb;
		size_t pl = 0;
		uint8_t m;
		int t;

		i++;			/* skip the '.' */
		pb = tb + i;
		while (i < tl && tb[i] != '.') {
			i++;
			pl++;
		}
		if (!pl)
			return perr(err, errn, line, "empty modifier");
		t = type_lookup(pb, pl);
		if (t >= 0) {
			in->type = (enum uir_type)t;
			have_type = 1;
		} else if (tok_is(pb, pl, "sat")) {
			in->saturate = 1;
		} else if (tok_is(pb, pl, "none")) {
			in->writemask = 0;
		} else if (mask_parse(pb, pl, &m) == 0) {
			in->writemask = m;
		} else {
			return perr(err, errn, line, "unknown modifier");
		}
	}
	if (!have_type)
		return perr(err, errn, line, "missing type suffix");

	p = skip_ws(p, opend);
	while (p < opend) {
		if (*p == '@') {
			p = scan_u32(p + 1, opend, &target);
			if (!p)
				return perr(err, errn, line, "bad branch target");
			have_target = 1;
		} else {
			if (nrefs >= UIR_MAX_SRC + 1)
				return perr(err, errn, line, "too many operands");
			p = parse_ref(p, opend, &refs[nrefs++]);
			if (!p)
				return perr(err, errn, line, "bad operand");
		}
		p = skip_ws(p, opend);
		if (p < opend) {
			if (*p != ',')
				return perr(err, errn, line, "expected ','");
			p = skip_ws(p + 1, opend);
		}
	}

	if (op_has_dst(in->op)) {
		if (!nrefs)
			return perr(err, errn, line, "missing destination");
		in->dst = refs[0];
		for (i = 1; i < nrefs; i++)
			in->src[i - 1] = refs[i];
		in->nsrc = (unsigned)(nrefs - 1);
	} else {
		for (i = 0; i < nrefs; i++)
			in->src[i] = refs[i];
		in->nsrc = (unsigned)nrefs;
	}
	if (have_target)
		in->branch_target = target;

comment:
	if (semi) {
		const char *cb = semi + 1;
		char *c;

		if (cb < e && *cb == ' ')
			cb++;
		c = priv_dup(s, cb, (size_t)(e - cb));
		if (!c)
			return perr(err, errn, line, "out of memory");
		in->comment = c;
	}
	return 0;
}

static int parse_line(struct uir_shader *s, const char *p, const char *e,
		      int line, char *err, size_t errn)
{
	const char *tb;
	size_t tl;
	uint32_t v;

	p = skip_ws(p, e);
	if (p >= e || *p == '#')
		return 0;
	p = next_tok(p, e, &tb, &tl);

	if (tok_is(tb, tl, "stage")) {
		next_tok(p, e, &tb, &tl);
		if (tok_is(tb, tl, "vertex"))
			s->stage = UIR_STAGE_VERTEX;
		else if (tok_is(tb, tl, "fragment"))
			s->stage = UIR_STAGE_FRAGMENT;
		else
			return perr(err, errn, line, "unknown stage");
		return 0;
	}
	if (tok_is(tb, tl, "kill")) {
		next_tok(p, e, &tb, &tl);
		if (tok_u32(tb, tl, &v) < 0)
			return perr(err, errn, line, "bad kill value");
		s->uses_kill = (uint8_t)v;
		return 0;
	}
	if (tok_is(tb, tl, "virt")) {
		next_tok(p, e, &tb, &tl);
		if (tok_u32(tb, tl, &s->nvirt) < 0)
			return perr(err, errn, line, "bad virt count");
		return 0;
	}
	if (tok_is(tb, tl, "labels")) {
		next_tok(p, e, &tb, &tl);
		if (tok_u32(tb, tl, &s->next_label) < 0)
			return perr(err, errn, line, "bad label count");
		return 0;
	}
	if (tok_is(tb, tl, "bind"))
		return parse_binding(s, p, e, line, err, errn);

	return parse_insn(s, tb, tl, p, e, line, err, errn);
}

struct uir_shader *uir_parse(const char *text, char *err, size_t errn)
{
	struct uir_shader *s;
	const char *p;
	int line = 0;

	if (!text) {
		set_err(err, errn, "line 0: no input");
		return NULL;
	}
	s = uir_shader_new(UIR_STAGE_VERTEX);
	if (!s) {
		set_err(err, errn, "line 0: out of memory");
		return NULL;
	}

	for (p = text; *p; ) {
		const char *e = line_end(p);

		line++;
		if (parse_line(s, p, e, line, err, errn) < 0) {
			uir_shader_free(s);
			return NULL;
		}
		p = (*e == '\n') ? e + 1 : e;
	}
	return s;
}

/* --- validation ------------------------------------------------------- */

static int verr(char *err, size_t errn, size_t i, const char *msg)
{
	set_err(err, errn, "insn %lu: %s", (unsigned long)i, msg);
	return -1;
}

int uir_validate(const struct uir_shader *s, char *err, size_t errn)
{
	unsigned char *written;
	int has_label = 0;
	size_t i, j;

	if (!s) {
		set_err(err, errn, "null shader");
		return -1;
	}

	for (i = 0; i < s->ninsns; i++) {
		if (s->insns[i].op != UIR_LABEL)
			continue;
		has_label = 1;
		for (j = 0; j < i; j++)
			if (s->insns[j].op == UIR_LABEL &&
			    s->insns[j].label_id == s->insns[i].label_id)
				return verr(err, errn, i, "duplicate label id");
	}

	for (i = 0; i < s->ninsns; i++) {
		const struct uir_insn *in = &s->insns[i];
		int tex;

		if ((int)in->op < 0 || in->op >= UIR_OP_COUNT)
			return verr(err, errn, i, "invalid opcode");
		if ((int)in->type < 0 || in->type > UIR_I10)
			return verr(err, errn, i, "invalid type");
		if (in->nsrc > UIR_MAX_SRC)
			return verr(err, errn, i, "too many sources");
		if (in->nsrc != (unsigned)op_nsrc[in->op])
			return verr(err, errn, i, "wrong source count");
		if (in->writemask > 0xf)
			return verr(err, errn, i, "invalid writemask");

		if (in->dst.cls == UIR_REG_IMM || in->dst.cls == UIR_REG_SAMPLER)
			return verr(err, errn, i, "invalid destination class");
		if (op_has_dst(in->op)) {
			if (in->dst.cls != UIR_REG_VIRT && in->dst.cls != UIR_REG_OUT)
				return verr(err, errn, i, "invalid destination class");
			if (in->dst.cls == UIR_REG_VIRT && in->dst.index >= s->nvirt)
				return verr(err, errn, i, "virtual register out of range");
		}

		tex = op_is_tex(in->op);
		if (tex && (in->nsrc < 2 || in->src[1].cls != UIR_REG_SAMPLER))
			return verr(err, errn, i, "texture op needs a sampler source");

		for (j = 0; j < in->nsrc; j++) {
			const struct uir_ref *r = &in->src[j];

			if (!cls_ok(r->cls))
				return verr(err, errn, i, "invalid source class");
			if (r->cls == UIR_REG_SAMPLER && !(tex && j == 1))
				return verr(err, errn, i, "misplaced sampler operand");
			if (r->cls == UIR_REG_VIRT && r->index >= s->nvirt)
				return verr(err, errn, i, "virtual register out of range");
		}

		if (in->op == UIR_BR || in->op == UIR_BRC) {
			int found = 0;

			for (j = 0; j < s->ninsns && !found; j++)
				found = s->insns[j].op == UIR_LABEL &&
					s->insns[j].label_id == in->branch_target;
			if (!found)
				return verr(err, errn, i, "branch to missing label");
		}
	}

	/* labels make a linear scan meaningless, so only then skip this check */
	if (has_label || !s->nvirt)
		return 0;
	written = calloc(s->nvirt, 1);
	if (!written) {
		set_err(err, errn, "out of memory");
		return -1;
	}
	for (i = 0; i < s->ninsns; i++) {
		const struct uir_insn *in = &s->insns[i];

		for (j = 0; j < in->nsrc; j++)
			if (in->src[j].cls == UIR_REG_VIRT &&
			    !written[in->src[j].index]) {
				free(written);
				return verr(err, errn, i, "undefined register read");
			}
		if (op_has_dst(in->op) && in->dst.cls == UIR_REG_VIRT)
			written[in->dst.index] = 1;
	}
	free(written);
	return 0;
}

/* --- self test -------------------------------------------------------- */

#ifdef UIR_IR_SELFTEST

static int nfail;

static char *print_alloc(const struct uir_shader *s, const char *tag)
{
	char small[8];
	char *b;
	int n, m, k;

	n = uir_print(s, NULL, 0);
	k = uir_print(s, small, sizeof small);
	if (k != n || strlen(small) >= sizeof small) {
		printf("  %s: truncated print returned %d, want %d\n", tag, k, n);
		nfail++;
	}
	b = malloc((size_t)n + 1);
	if (!b) {
		printf("  %s: out of memory\n", tag);
		nfail++;
		return NULL;
	}
	m = uir_print(s, b, (size_t)n + 1);
	if (m != n || strlen(b) != (size_t)n) {
		printf("  %s: sizing mismatch %d vs %d\n", tag, n, m);
		nfail++;
	}
	return b;
}

static int str_eq(const char *a, const char *b)
{
	if (!a || !b)
		return a == b;
	return strcmp(a, b) == 0;
}

static int ref_eq(const struct uir_ref *a, const struct uir_ref *b)
{
	return a->cls == b->cls && a->index == b->index &&
	       a->swizzle == b->swizzle && a->negate == b->negate &&
	       a->absolute == b->absolute &&
	       memcmp(a->imm, b->imm, sizeof a->imm) == 0;
}

static int cmp_shader(const struct uir_shader *a, const struct uir_shader *b)
{
	size_t i, j;
	int bad = 0;

	if (a->stage != b->stage)
		printf("  stage differs\n"), bad++;
	if (a->ninsns != b->ninsns) {
		printf("  ninsns %lu vs %lu\n", (unsigned long)a->ninsns,
		       (unsigned long)b->ninsns);
		return 1;
	}
	if (a->nvirt != b->nvirt)
		printf("  nvirt differs\n"), bad++;
	if (a->next_label != b->next_label)
		printf("  next_label differs\n"), bad++;
	if (a->uses_kill != b->uses_kill)
		printf("  uses_kill differs\n"), bad++;
	if (a->nbindings != b->nbindings) {
		printf("  nbindings %lu vs %lu\n", (unsigned long)a->nbindings,
		       (unsigned long)b->nbindings);
		return 1;
	}

	for (i = 0; i < a->nbindings; i++) {
		const struct uir_binding *x = &a->bindings[i], *y = &b->bindings[i];

		if (x->cls != y->cls || x->index != y->index || x->slot != y->slot ||
		    x->components != y->components || !str_eq(x->name, y->name))
			printf("  binding %lu differs\n", (unsigned long)i), bad++;
	}

	for (i = 0; i < a->ninsns; i++) {
		const struct uir_insn *x = &a->insns[i], *y = &b->insns[i];

		if (x->op != y->op || x->type != y->type || x->nsrc != y->nsrc ||
		    x->writemask != y->writemask || x->saturate != y->saturate ||
		    x->branch_target != y->branch_target ||
		    x->label_id != y->label_id || !str_eq(x->comment, y->comment)) {
			printf("  insn %lu header differs\n", (unsigned long)i);
			bad++;
			continue;
		}
		if (!ref_eq(&x->dst, &y->dst))
			printf("  insn %lu dst differs\n", (unsigned long)i), bad++;
		for (j = 0; j < UIR_MAX_SRC; j++)
			if (!ref_eq(&x->src[j], &y->src[j]))
				printf("  insn %lu src%lu differs\n",
				       (unsigned long)i, (unsigned long)j), bad++;
	}
	return bad;
}

static int roundtrip(struct uir_shader *s, const char *tag)
{
	struct uir_shader *r;
	char err[128] = "";
	char *t1, *t2;
	int bad = 0;

	t1 = print_alloc(s, tag);
	if (!t1)
		return 1;
	r = uir_parse(t1, err, sizeof err);
	if (!r) {
		printf("  %s: parse failed: %s\n", tag, err);
		free(t1);
		nfail++;
		return 1;
	}
	t2 = print_alloc(r, tag);
	if (t2 && strcmp(t1, t2)) {
		size_t i;

		for (i = 0; t1[i] && t2[i] && t1[i] == t2[i]; i++)
			;
		printf("  %s: text differs at offset %lu\n", tag, (unsigned long)i);
		bad++;
	}
	bad += cmp_shader(s, r);
	free(t1);
	free(t2);
	uir_shader_free(r);
	if (bad)
		nfail++;
	printf("%s: %s\n", bad ? "FAIL" : "PASS", tag);
	return bad;
}

static struct uir_shader *build_vertex(void)
{
	struct uir_shader *s = uir_shader_new(UIR_STAGE_VERTEX);
	struct uir_binding b;
	struct uir_insn *in;
	uint32_t v0, v1, v2;

	memset(&b, 0, sizeof b);
	b.cls = UIR_REG_IN; b.index = 0; b.slot = 0; b.components = 4;
	b.name = "vPosition";
	uir_add_binding(s, &b);
	b.cls = UIR_REG_IN; b.index = 1; b.slot = 1; b.components = 3;
	b.name = "a \"quoted\\odd\" name";
	uir_add_binding(s, &b);
	b.cls = UIR_REG_UNIFORM; b.index = 2; b.slot = 16; b.components = 4;
	b.name = NULL;
	uir_add_binding(s, &b);
	b.cls = UIR_REG_OUT; b.index = 0; b.slot = 0; b.components = 4;
	b.name = "gl_Position";
	uir_add_binding(s, &b);
	b.cls = UIR_REG_TEXCOORD; b.index = 3; b.slot = 3; b.components = 2;
	b.name = NULL;
	uir_add_binding(s, &b);

	v0 = uir_alloc_virt(s);
	v1 = uir_alloc_virt(s);
	v2 = uir_alloc_virt(s);

	in = uir_emit(s, UIR_MOV);
	in->dst = uir_reg(UIR_REG_VIRT, v0);
	in->src[0] = uir_reg(UIR_REG_IN, 0);
	in->nsrc = 1;
	in->comment = "load position";

	in = uir_emit(s, UIR_MAD);
	in->dst = uir_reg(UIR_REG_VIRT, v1);
	in->writemask = 0x7;
	in->src[0] = uir_swz(uir_reg(UIR_REG_IN, 1), UIR_SWZ_XXXX);
	in->src[1] = uir_neg(uir_reg(UIR_REG_UNIFORM, 2));
	in->src[2] = uir_reg(UIR_REG_VIRT, v0);
	in->src[2].absolute = 1;
	in->nsrc = 3;

	in = uir_emit(s, UIR_CROSS);
	in->dst = uir_reg(UIR_REG_VIRT, v2);
	in->saturate = 1;
	in->src[0] = uir_swz(uir_reg(UIR_REG_VIRT, v0), UIR_SWZ(1, 2, 0, 3));
	in->src[1] = uir_neg(uir_swz(uir_reg(UIR_REG_VIRT, v1), UIR_SWZ_WWWW));
	in->src[1].absolute = 1;
	in->nsrc = 2;

	in = uir_emit(s, UIR_DP4);
	in->dst = uir_reg(UIR_REG_OUT, 0);
	in->writemask = 0x1;
	in->src[0] = uir_reg(UIR_REG_VIRT, v2);
	in->src[1] = uir_imm4(0.1f, -0.0f, 1e-30f, 3.4e38f);
	in->nsrc = 2;
	in->comment = "project";

	in = uir_emit(s, UIR_EMIT);
	in = uir_emit(s, UIR_RET);
	(void)in;
	return s;
}

static struct uir_shader *build_fragment(void)
{
	struct uir_shader *s = uir_shader_new(UIR_STAGE_FRAGMENT);
	struct uir_binding b;
	struct uir_insn *in;
	uint32_t lbl;

	s->uses_kill = 1;
	memset(&b, 0, sizeof b);
	b.cls = UIR_REG_TEXCOORD; b.index = 0; b.slot = 0; b.components = 4;
	b.name = "vTexCoord";
	uir_add_binding(s, &b);
	b.cls = UIR_REG_SAMPLER; b.index = 0; b.slot = 0; b.components = 1;
	b.name = "uTex";
	uir_add_binding(s, &b);
	b.cls = UIR_REG_IMM; b.index = 0; b.slot = 0; b.components = 4;
	b.name = NULL;
	uir_add_binding(s, &b);

	s->nvirt = 4;
	lbl = uir_alloc_label(s);

	in = uir_emit(s, UIR_TEX);
	in->type = UIR_I8;
	in->dst = uir_reg(UIR_REG_VIRT, 0);
	in->src[0] = uir_reg(UIR_REG_TEXCOORD, 0);
	in->src[1] = uir_reg(UIR_REG_SAMPLER, 0);
	in->nsrc = 2;

	in = uir_emit(s, UIR_TEXPROJ);
	in->dst = uir_reg(UIR_REG_VIRT, 1);
	in->src[0] = uir_reg(UIR_REG_TEXCOORD, 0);
	in->src[1] = uir_reg(UIR_REG_SAMPLER, 0);
	in->nsrc = 2;

	in = uir_emit(s, UIR_TEXLOD);
	in->dst = uir_reg(UIR_REG_VIRT, 2);
	in->src[0] = uir_reg(UIR_REG_TEXCOORD, 0);
	in->src[1] = uir_reg(UIR_REG_SAMPLER, 0);
	in->src[2] = uir_imm1(0.5f);
	in->nsrc = 3;
	in->comment = "explicit lod";

	in = uir_emit(s, UIR_BRC);
	in->src[0] = uir_swz(uir_reg(UIR_REG_VIRT, 0), UIR_SWZ_WWWW);
	in->nsrc = 1;
	in->branch_target = lbl;

	in = uir_emit(s, UIR_KILL);
	in->src[0] = uir_neg(uir_reg(UIR_REG_VIRT, 1));
	in->nsrc = 1;

	in = uir_emit(s, UIR_LABEL);
	in->label_id = lbl;
	in->comment = "skip the kill";

	in = uir_emit(s, UIR_MUL);
	in->type = UIR_I10;
	in->saturate = 1;
	in->dst = uir_reg(UIR_REG_VIRT, 3);
	in->writemask = 0;
	in->src[0] = uir_reg(UIR_REG_VIRT, 0);
	in->src[1] = uir_reg(UIR_REG_VIRT, 2);
	in->nsrc = 2;

	in = uir_emit(s, UIR_MOV);
	in->dst = uir_reg(UIR_REG_OUT, 0);
	in->src[0] = uir_reg(UIR_REG_VIRT, 3);
	in->nsrc = 1;

	in = uir_emit(s, UIR_EMIT);
	in = uir_emit(s, UIR_RET);
	(void)in;
	return s;
}

static struct uir_shader *build_torture(void)
{
	static const float immv[8] = {
		0.1f, -0.0f, 1e-30f, 3.4e38f, -1.5f, 0.0f, 1e30f, -3.4e38f
	};
	static const enum uir_regclass scls[5] = {
		UIR_REG_VIRT, UIR_REG_IN, UIR_REG_UNIFORM, UIR_REG_TEXCOORD,
		UIR_REG_IMM
	};
	struct uir_shader *s = uir_shader_new(UIR_STAGE_FRAGMENT);
	struct uir_binding b;
	struct uir_insn *in;
	int op, c, sw, na;

	s->uses_kill = 1;
	s->nvirt = 32;
	s->next_label = 7;

	memset(&b, 0, sizeof b);
	for (c = 0; c <= UIR_REG_SAMPLER; c++) {
		b.cls = (enum uir_regclass)c;
		b.index = (uint32_t)c;
		b.slot = (uint32_t)(c * 4 + 1);
		b.components = (uint8_t)(c % 4 + 1);
		b.name = (c & 1) ? NULL : "binding \\ \"name\"";
		uir_add_binding(s, &b);
	}

	for (op = 0; op < UIR_OP_COUNT; op++) {
		unsigned j, n;

		in = uir_emit(s, (enum uir_op)op);
		if (op == UIR_LABEL) {
			in->label_id = 3;
			in->comment = "the only label";
			continue;
		}
		in->type = (enum uir_type)(op % 5);
		in->saturate = (uint8_t)(op % 3 == 0);
		if (op_has_dst(in->op)) {
			in->dst = uir_reg((op & 1) ? UIR_REG_VIRT : UIR_REG_OUT,
					  (uint32_t)(op % 8));
			in->dst.swizzle = (uint8_t)(op * 7);
			in->writemask = (uint8_t)(op & 0xf);
		}
		n = op_nsrc[op];
		in->nsrc = n;
		for (j = 0; j < n; j++) {
			int k = (op + (int)j) % 5;

			if (op_is_tex(in->op) && j == 1) {
				in->src[j] = uir_reg(UIR_REG_SAMPLER, j);
				continue;
			}
			if (scls[k] == UIR_REG_IMM) {
				int o = (op + (int)j) % 5;

				in->src[j] = uir_imm4(immv[o], immv[o + 1],
						      immv[o + 2], immv[o + 3]);
			} else {
				in->src[j] = uir_reg(scls[k], (uint32_t)(op + (int)j));
			}
			in->src[j].swizzle = (uint8_t)(op * 11 + (int)j * 3);
			in->src[j].negate = (uint8_t)((op + (int)j) & 1);
			in->src[j].absolute = (uint8_t)(((op + (int)j) >> 1) & 1);
		}
		if (in->op == UIR_BR || in->op == UIR_BRC)
			in->branch_target = 3;
		if (op % 4 == 0)
			in->comment = "op comment";
	}

	/* every swizzle against every negate/absolute combination */
	for (sw = 0; sw < 256; sw++)
		for (na = 0; na < 4; na++) {
			in = uir_emit(s, UIR_MOV);
			in->dst = uir_reg(UIR_REG_VIRT, (uint32_t)(sw % 32));
			in->src[0] = uir_swz(uir_reg(UIR_REG_UNIFORM, (uint32_t)sw),
					     (uint8_t)sw);
			in->src[0].negate = (uint8_t)(na & 1);
			in->src[0].absolute = (uint8_t)((na >> 1) & 1);
			in->nsrc = 1;
		}
	return s;
}

static void check_validate(void)
{
	struct uir_shader *s;
	char err[128];
	int bad = 0;

	s = build_vertex();
	if (uir_validate(s, err, sizeof err) != 0) {
		printf("  vertex should validate: %s\n", err);
		bad++;
	}
	uir_shader_free(s);

	s = build_fragment();
	if (uir_validate(s, err, sizeof err) != 0) {
		printf("  fragment should validate: %s\n", err);
		bad++;
	}
	uir_shader_free(s);

	s = uir_shader_new(UIR_STAGE_VERTEX);
	s->nvirt = 2;
	uir_emit(s, UIR_MOV)->nsrc = 0;
	if (uir_validate(s, err, sizeof err) == 0) {
		printf("  wrong source count not caught\n");
		bad++;
	}
	uir_shader_free(s);

	s = uir_shader_new(UIR_STAGE_VERTEX);
	s->nvirt = 2;
	{
		struct uir_insn *in = uir_emit(s, UIR_MOV);

		in->dst = uir_reg(UIR_REG_VIRT, 0);
		in->src[0] = uir_reg(UIR_REG_VIRT, 1);
		in->nsrc = 1;
	}
	if (uir_validate(s, err, sizeof err) == 0) {
		printf("  undefined read not caught\n");
		bad++;
	}
	uir_shader_free(s);

	s = uir_shader_new(UIR_STAGE_VERTEX);
	uir_emit(s, UIR_BR)->branch_target = 9;
	if (uir_validate(s, err, sizeof err) == 0) {
		printf("  missing branch label not caught\n");
		bad++;
	}
	uir_shader_free(s);

	s = uir_shader_new(UIR_STAGE_VERTEX);
	uir_emit(s, UIR_LABEL)->label_id = 1;
	uir_emit(s, UIR_LABEL)->label_id = 1;
	if (uir_validate(s, err, sizeof err) == 0) {
		printf("  duplicate label not caught\n");
		bad++;
	}
	uir_shader_free(s);

	s = uir_shader_new(UIR_STAGE_FRAGMENT);
	s->nvirt = 1;
	{
		struct uir_insn *in = uir_emit(s, UIR_ADD);

		in->dst = uir_reg(UIR_REG_VIRT, 0);
		in->src[0] = uir_reg(UIR_REG_SAMPLER, 0);
		in->src[1] = uir_reg(UIR_REG_IN, 0);
		in->nsrc = 2;
	}
	if (uir_validate(s, err, sizeof err) == 0) {
		printf("  misplaced sampler not caught\n");
		bad++;
	}
	uir_shader_free(s);

	if (bad)
		nfail++;
	printf("%s: validate\n", bad ? "FAIL" : "PASS");
}

static void check_parse_errors(void)
{
	static const char *const bad[] = {
		"stage sideways\n",
		"  mov v0, v1\n",
		"  frobnicate.f32 v0, v1\n",
		"  mov.f32 v0 v1\n",
		"  mov.f32 v0, #(1,2,3)\n",
		"  mov.f32 v0, v1.q\n",
		"bind bogus 0 slot 0 comp 4\n",
		"bind in 0 slot 0 comp 4 name \"unterminated\n",
		"label x:\n",
		"  mov.f32.xq v0, v1\n"
	};
	size_t i;
	int fails = 0;

	for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
		char err[128] = "";
		struct uir_shader *s = uir_parse(bad[i], err, sizeof err);

		if (s) {
			printf("  input %lu should not parse\n", (unsigned long)i);
			uir_shader_free(s);
			fails++;
		} else if (strncmp(err, "line ", 5)) {
			printf("  input %lu error lacks line number: %s\n",
			       (unsigned long)i, err);
			fails++;
		}
	}
	if (fails)
		nfail++;
	printf("%s: parse errors\n", fails ? "FAIL" : "PASS");
}

int main(void)
{
	struct uir_shader *s;

	s = build_vertex();
	roundtrip(s, "vertex");
	uir_shader_free(s);

	s = build_fragment();
	roundtrip(s, "fragment");
	uir_shader_free(s);

	s = build_torture();
	roundtrip(s, "torture");
	uir_shader_free(s);

	check_validate();
	check_parse_errors();

	printf("%s: %d failing check%s\n", nfail ? "FAILED" : "OK", nfail,
	       nfail == 1 ? "" : "s");
	return nfail != 0;
}

#endif /* UIR_IR_SELFTEST */
