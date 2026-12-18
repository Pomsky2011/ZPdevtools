/*
 * cpudialect.h - assembly dialects for cpuasm (docs/cpu/dialects.md).
 *
 * Included by cpuasm.c (not a translation unit of its own, so the DOS build stays one file per tool). A dialect is a front end: it turns a line written in the
 * Intel, AT&T or "clean" syntax into one or more lines of the native syntax, and cpuasm assembles those exactly as it always did. Nothing here emits a byte, so a
 * dialect can only spell what the native assembler already says: a program has the same bytes in every dialect.
 *
 *   native   LDA $04 / LDA !$1234 / LDA >$800200,X           (the default, unchanged)
 *   clean    native mnemonics, the address size spelled out: z:$04  a:$1234  f:$800200, and JMP is the near jump
 *   intel    mov ax, [bp+4]  /  mov ax, ds:[0x1234]  /  mov ax, far [0x80:0x0200+si]
 *   att      movw 4(%bp), %ax  /  movw %ds:0x1234, %ax  /  movw far 0x800200(,%si), %ax
 *
 * Registers (Intel and AT&T): ax/al = A (16/8 bits by the M flag), si/sil = X, di/dil = Y (X flag), bp = D, sp = SP, ds = DB, cs = PB.
 * [bp+n] is direct page, [sp+n] stack relative, [n] and ds:[n] DB-relative absolute, far [n] a 24-bit address, [[...]] a pointer followed.
 * Any native mnemonic still works (its operand in the dialect's syntax); "n.mnemonic" passes the whole line through as native.
 *
 * C89 (tests/c89/check.sh). Uses cpuasm.c's parse_number, find_equate, equates, error and assemble_line.
 */
#ifndef CPUDIALECT_H
#define CPUDIALECT_H

typedef enum { DIA_NATIVE = 0, DIA_CLEAN, DIA_INTEL, DIA_ATT } Dialect;

static Dialect dia_default = DIA_NATIVE;   /* --syntax: what every file starts in */
static Dialect dia_current = DIA_NATIVE;   /* what the file being assembled is in now (.syntax) */
static int dia_a16 = 0;                    /* what the translator believes M says: 0 = A is 8 bits (the reset state) */
static int dia_i16 = 0;                    /* ... and X */
static int dia_auto = 0;                   /* .autowidth on: insert REP/SEP instead of reporting a width mismatch */
static int dia_busy = 0;                   /* assemble_line is assembling a translated line */

#define DIA_MAXOUT 4

typedef enum { K_NONE = 0, K_REG, K_IMM, K_MEM } OpKind;
typedef enum { R_NONE = 0, R_A8, R_A16, R_X8, R_X16, R_Y8, R_Y16, R_D, R_SP, R_DB, R_PB } RegName;
typedef enum { S_ABS = 0, S_DP, S_STACK } MemSpace;

typedef struct {
    OpKind kind;
    RegName reg;
    char val[MAX_LINE];      /* an immediate, or the address / displacement of a memory operand ("" = none) */
    MemSpace space;          /* where the base register points: DB (no base), D (bp), the stack (sp) */
    int far_;                /* a 24-bit address, or a 24-bit pointer */
    int ptr;                 /* the operand names a pointer; the data is where it points */
    int idx;                 /* 'X' or 'Y': added to the address (for a pointer: to where the pointer is) */
    int pidx;                /* 'Y': added after following the pointer */
} Opd;

/* ---- helpers ---- */

static void dia_trim(char *s) {
    size_t n = strlen(s), a = 0;
    while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    while (s[a] && isspace((unsigned char)s[a])) a++;
    if (a) memmove(s, s + a, strlen(s + a) + 1);
}

static void dia_lower(char *s) {
    for (; *s; s++) *s = (char)tolower((unsigned char)*s);
}

static int dia_eq(const char *a, const char *b) {
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return *a == *b;
}

/* Does s start with the lower-case word w, followed by a blank, ':' , '[' , '%' , '*' or the end? Returns the length of w, else 0. */
static size_t dia_word(const char *s, const char *w) {
    size_t n = strlen(w), i;
    for (i = 0; i < n; i++)
        if (tolower((unsigned char)s[i]) != w[i]) return 0;
    if (s[n] == '\0' || isspace((unsigned char)s[n]) || s[n] == ':' || s[n] == '[' || s[n] == '%' || s[n] == '*') return n;
    return 0;
}

static void dia_err(const char *what, const char *text) {
    char msg[2 * MAX_LINE + 96];
    sprintf(msg, "%s: %s", what, text);
    error(msg);
}

/* Splits at the top-level commas (not inside [] or ()). Returns the count, or -1 for more than max. */
static int dia_split(char *s, char *parts[], int max) {
    int depth = 0, n = 0, i;
    char *p;
    if (!*s) return 0;
    parts[n++] = s;
    for (p = s; *p; p++) {
        if (*p == '[' || *p == '(') depth++;
        else if (*p == ']' || *p == ')') depth--;
        else if (*p == ',' && depth == 0) {
            *p = '\0';
            if (n >= max) return -1;
            parts[n++] = p + 1;
        }
    }
    for (i = 0; i < n; i++) dia_trim(parts[i]);
    return n;
}

static RegName dia_reg_lookup(const char *name) {
    if (dia_eq(name, "ax")) return R_A16;
    if (dia_eq(name, "al")) return R_A8;
    if (dia_eq(name, "si")) return R_X16;
    if (dia_eq(name, "sil")) return R_X8;
    if (dia_eq(name, "di")) return R_Y16;
    if (dia_eq(name, "dil")) return R_Y8;
    if (dia_eq(name, "bp")) return R_D;
    if (dia_eq(name, "sp")) return R_SP;
    if (dia_eq(name, "ds")) return R_DB;
    if (dia_eq(name, "cs")) return R_PB;
    return R_NONE;
}

/* A number or an equate (value in *v, native spelling in out, returns 1), or a label (returns 0, out = the name). */
static int dia_value(const char *text, uint32_t *v, char *out) {
    uint32_t x;
    int e;
    if (parse_number(text, &x)) { *v = x; sprintf(out, "$%lX", (unsigned long)x); return 1; }
    e = find_equate(text);
    if (e >= 0) { *v = equates[e].value; sprintf(out, "$%lX", (unsigned long)equates[e].value); return 1; }
    *v = 0;
    strcpy(out, text);
    return 0;
}

/* ---- the native spelling of a memory operand ---- */

static int dia_native_mem(const Opd *o, char *out, const char *text) {
    char v[MAX_LINE];
    uint32_t n = 0;
    int isnum = 0;
    char ix[3];

    if (o->val[0]) isnum = dia_value(o->val, &n, v);
    else { strcpy(v, "$0"); isnum = 1; n = 0; }
    ix[0] = '\0';
    if (o->idx) { ix[0] = ','; ix[1] = (char)o->idx; ix[2] = '\0'; }

    if (o->ptr) {
        if (o->space == S_DP) {
            if (!isnum || n > 0xFF) { dia_err("a direct page pointer needs an offset 0-255", text); return -1; }
            if (o->far_) {
                if (o->idx) { dia_err("a 24-bit pointer cannot be indexed before it is followed (index after it, with di)", text); return -1; }
                sprintf(out, "[$%02lX]%s", (unsigned long)n, o->pidx ? ",Y" : "");
            } else if (o->pidx) {
                if (o->idx) { dia_err("a pointer is indexed before or after it is followed, not both", text); return -1; }
                sprintf(out, "($%02lX),Y", (unsigned long)n);
            } else sprintf(out, "($%02lX%s)", (unsigned long)n, ix);
            return 0;
        }
        if (o->space == S_STACK) {
            if (!isnum || n > 0xFF || !o->pidx || o->far_) { dia_err("the stack-relative pointer is [[sp+n]+di], 0 <= n <= 255", text); return -1; }
            sprintf(out, "($%02lX,S),Y", (unsigned long)n);
            return 0;
        }
        /* a pointer in memory (JMP / JSR): read from bank 0 */
        if (o->pidx) { dia_err("a pointer in memory cannot be followed by an index", text); return -1; }
        if (o->far_) {
            if (o->idx) { dia_err("no indexed 24-bit jump pointer", text); return -1; }
            sprintf(out, "![%s]", v);
        } else sprintf(out, "!(%s%s)", v, ix);
        return 0;
    }
    if (o->space == S_DP) {
        if (!isnum || n > 0xFF) { dia_err("a direct page offset needs a number 0-255", text); return -1; }
        if (o->far_) { dia_err("far does not combine with bp", text); return -1; }
        sprintf(out, "$%02lX%s", (unsigned long)n, ix);
        return 0;
    }
    if (o->space == S_STACK) {
        if (!isnum || n > 0xFF || o->idx || o->far_) { dia_err("the stack-relative form is [sp+n], 0 <= n <= 255", text); return -1; }
        sprintf(out, "$%02lX,S", (unsigned long)n);
        return 0;
    }
    if (!o->val[0]) { dia_err("an address is needed", text); return -1; }
    if (o->far_) sprintf(out, ">%s%s", v, ix);
    else sprintf(out, "!%s%s", v, ix);
    return 0;
}

/* ---- parsing the inside of [ ] (Intel) ---- */

/* body = the text between brackets. Terms are joined by '+': bp, sp, si, di, one value (or bank:off), and at most one nested [pointer]. */
static int dia_mem_body(char *body, Opd *o, const char *whole, int allow_nested) {
    char *terms[8];
    int nt = 0, i, depth = 0, nvalue = 0, nbase = 0, outer_idx = 0;
    char *p;
    char *nested = NULL;

    terms[nt++] = body;
    for (p = body; *p; p++) {
        if (*p == '[') depth++;
        else if (*p == ']') depth--;
        else if (*p == '+' && depth == 0) {
            *p = '\0';
            if (nt >= 8) { dia_err("too many terms in an address", whole); return -1; }
            terms[nt++] = p + 1;
        }
    }
    for (i = 0; i < nt; i++) {
        RegName r;
        dia_trim(terms[i]);
        if (!terms[i][0]) { dia_err("an empty term in an address", whole); return -1; }
        if (terms[i][0] == '[') {
            size_t l = strlen(terms[i]);
            if (!allow_nested || nested || terms[i][l - 1] != ']') { dia_err("a bad [pointer] term in an address", whole); return -1; }
            terms[i][l - 1] = '\0';
            nested = terms[i] + 1;
            continue;
        }
        r = dia_reg_lookup(terms[i]);
        if (r == R_D) { nbase++; o->space = S_DP; }
        else if (r == R_SP) { nbase++; o->space = S_STACK; }
        else if (r == R_X16 || r == R_X8 || r == R_Y16 || r == R_Y8) {
            if (outer_idx) { dia_err("two index registers in one address", whole); return -1; }
            outer_idx = (r == R_X16 || r == R_X8) ? 'X' : 'Y';
        } else if (r != R_NONE) { dia_err("this register cannot be in an address (bp, sp, si and di can)", whole); return -1; }
        else {
            char *colon = strchr(terms[i], ':');
            if (nvalue++) { dia_err("two values in an address (write them as one)", whole); return -1; }
            if (colon) {
                uint32_t bank, off;
                *colon = '\0';
                dia_trim(terms[i]);
                dia_trim(colon + 1);
                if (!parse_number(terms[i], &bank) || !parse_number(colon + 1, &off) || bank > 0xFF || off > 0xFFFF) {
                    dia_err("bank:offset needs two numbers (bank 0-255, offset 0-65535)", whole);
                    return -1;
                }
                sprintf(o->val, "$%lX", (unsigned long)((bank << 16) | off));
                o->far_ = 1;
            } else strcpy(o->val, terms[i]);
        }
    }
    if (nbase > 1) { dia_err("bp and sp cannot both be in one address", whole); return -1; }
    if (nested) {
        Opd inner;
        if (nvalue || nbase) { dia_err("a [pointer] term stands alone, optionally followed by + di", whole); return -1; }
        if (outer_idx == 'X') { dia_err("to index with si, put it inside the pointer: [[bp+si+n]]", whole); return -1; }
        memset(&inner, 0, sizeof(inner));
        if (dia_mem_body(nested, &inner, whole, 0) < 0) return -1;
        if (inner.far_) { dia_err("write far before the whole operand, not a bank:offset inside the pointer", whole); return -1; }
        o->ptr = 1;
        o->space = inner.space;
        o->idx = inner.idx;
        o->pidx = (outer_idx == 'Y') ? 'Y' : 0;
        strcpy(o->val, inner.val);
        return 0;
    }
    o->idx = outer_idx;
    return 0;
}

/* ---- Intel operand ---- */

static int dia_parse_intel(const char *text, Opd *o) {
    char buf[MAX_LINE];
    char *p;
    size_t k;
    int again;

    memset(o, 0, sizeof(*o));
    strncpy(buf, text, MAX_LINE - 1);
    buf[MAX_LINE - 1] = '\0';
    dia_trim(buf);
    p = buf;
    do {
        again = 0;
        if ((k = dia_word(p, "far")) != 0) { o->far_ = 1; p += k; again = 1; }
        else if ((k = dia_word(p, "byte")) != 0 || (k = dia_word(p, "word")) != 0 || (k = dia_word(p, "dword")) != 0) { p += k; again = 1; }
        else if ((k = dia_word(p, "ptr")) != 0) { p += k; again = 1; }
        while (*p && isspace((unsigned char)*p)) p++;
    } while (again);

    if (dia_reg_lookup(p) != R_NONE && !o->far_) { o->kind = K_REG; o->reg = dia_reg_lookup(p); return 0; }

    /* a segment prefix */
    if ((k = dia_word(p, "ds")) != 0 && p[k] == ':') {
        p += k + 1;
        while (*p && isspace((unsigned char)*p)) p++;
        if (*p != '[') { dia_err("ds: goes before a [memory operand]", text); return -1; }
    } else if (((k = dia_word(p, "es")) != 0 || (k = dia_word(p, "cs")) != 0 || (k = dia_word(p, "ss")) != 0 || (k = dia_word(p, "fs")) != 0 || (k = dia_word(p, "gs")) != 0) && p[k] == ':') {
        dia_err("this CPU has only the data bank (ds:); there is no es:, cs:, ss:, fs: or gs: access", text);
        return -1;
    }
    if (*p == '[') {
        size_t l = strlen(p);
        if (p[l - 1] != ']') { dia_err("an unclosed [", text); return -1; }
        p[l - 1] = '\0';
        o->kind = K_MEM;
        return dia_mem_body(p + 1, o, text, 1);
    }
    if ((k = dia_word(p, "offset")) != 0) p += k;
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) { dia_err("an operand is missing", text); return -1; }
    o->kind = K_IMM;
    strcpy(o->val, p);
    return 0;
}

/* ---- AT&T operand: %reg, $imm, [*]disp(%base,%index)[(%di)], %ds:disp, far disp ---- */

static int dia_att_reg(const char *s, RegName *r) {
    if (*s != '%') return 0;
    *r = dia_reg_lookup(s + 1);
    return *r != R_NONE;
}

static int dia_parse_att(const char *text, Opd *o) {
    char buf[MAX_LINE];
    char disp[MAX_LINE];
    char *p, *lp, *rp;
    size_t k;
    RegName r;
    int star = 0;

    memset(o, 0, sizeof(*o));
    strncpy(buf, text, MAX_LINE - 1);
    buf[MAX_LINE - 1] = '\0';
    dia_trim(buf);
    p = buf;
    if ((k = dia_word(p, "far")) != 0) { o->far_ = 1; p += k; while (*p && isspace((unsigned char)*p)) p++; }
    if (*p == '*') { star = 1; p++; while (*p && isspace((unsigned char)*p)) p++; }
    if (dia_att_reg(p, &r) && !o->far_ && !star) { o->kind = K_REG; o->reg = r; return 0; }
    if (*p == '$' && !star && !o->far_) {
        o->kind = K_IMM;
        strcpy(o->val, p + 1);
        if (!o->val[0]) { dia_err("an immediate needs a value after $", text); return -1; }
        return 0;
    }
    if (*p == '%') {
        /* %ds:disp... */
        if ((k = dia_word(p + 1, "ds")) != 0 && p[1 + k] == ':') p += k + 2;
        else { dia_err("only the data bank segment (%ds:) can prefix an address", text); return -1; }
    }
    o->kind = K_MEM;
    o->ptr = star;
    lp = strchr(p, '(');
    if (!lp) {
        if (!*p) { dia_err("an address is needed", text); return -1; }
        strcpy(o->val, p);
        if (strchr(o->val, ':')) {
            char *colon = strchr(o->val, ':');
            uint32_t bank, off;
            *colon = '\0';
            if (!parse_number(o->val, &bank) || !parse_number(colon + 1, &off) || bank > 0xFF || off > 0xFFFF) { dia_err("bank:offset needs two numbers", text); return -1; }
            sprintf(disp, "$%lX", (unsigned long)((bank << 16) | off));
            strcpy(o->val, disp);
            o->far_ = 1;
        }
        return 0;
    }
    k = (size_t)(lp - p);
    memcpy(disp, p, k);
    disp[k] = '\0';
    dia_trim(disp);
    strcpy(o->val, disp);
    rp = strchr(lp, ')');
    if (!rp) { dia_err("an unclosed (", text); return -1; }
    {
        char inside[MAX_LINE];
        char *parts[3];
        int np;
        size_t il = (size_t)(rp - lp - 1);
        memcpy(inside, lp + 1, il);
        inside[il] = '\0';
        /* "(,%si)": an empty base */
        np = 0;
        {
            char *q = inside;
            parts[np++] = q;
            for (; *q; q++) if (*q == ',') { *q = '\0'; if (np < 3) parts[np++] = q + 1; }
        }
        for (k = 0; (int)k < np; k++) dia_trim(parts[k]);
        if (np >= 1 && parts[0][0]) {
            if (!dia_att_reg(parts[0], &r)) { dia_err("a base register is %bp or %sp", text); return -1; }
            if (r == R_D) o->space = S_DP;
            else if (r == R_SP) o->space = S_STACK;
            else { dia_err("a base register is %bp or %sp", text); return -1; }
        }
        if (np >= 2) {
            if (!dia_att_reg(parts[1], &r) || (r != R_X16 && r != R_X8 && r != R_Y16 && r != R_Y8)) { dia_err("an index register is %si or %di", text); return -1; }
            o->idx = (r == R_X16 || r == R_X8) ? 'X' : 'Y';
        }
        if (np > 2) { dia_err("too many registers in ( )", text); return -1; }
    }
    /* "(%di)" after the pointer: indexed after it is followed */
    p = rp + 1;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p == '(') {
        char *rp2 = strchr(p, ')');
        char inner[64];
        size_t il;
        RegName r2;
        if (!rp2 || !star) { dia_err("a second (%di) is only for a * pointer", text); return -1; }
        il = (size_t)(rp2 - p - 1);
        if (il >= sizeof(inner)) { dia_err("bad (%di)", text); return -1; }
        memcpy(inner, p + 1, il);
        inner[il] = '\0';
        dia_trim(inner);
        if (!dia_att_reg(inner, &r2) || (r2 != R_Y16 && r2 != R_Y8)) { dia_err("only (%di) can follow a pointer", text); return -1; }
        o->pidx = 'Y';
        p = rp2 + 1;
    }
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p) { dia_err("junk after the address", text); return -1; }
    return 0;
}

/* ---- width tracking ---- */

static int dia_put(char out[][MAX_LINE], int *n, const char *mn, const char *opnd) {
    if (*n >= DIA_MAXOUT) { error("dialect line expands to too many instructions"); return -1; }
    if (strlen(mn) + (opnd ? strlen(opnd) : 0) + 2 > MAX_LINE - 1) { error("the translated line is too long"); return -1; }
    if (opnd && *opnd) sprintf(out[*n], "%s %s", mn, opnd);
    else strcpy(out[*n], mn);
    (*n)++;
    return 0;
}

/* The register names say how wide the register is. If the M/X flag the translator knows disagrees: an error, or (.autowidth on) a REP/SEP in front. */
static int dia_width(char out[][MAX_LINE], int *n, RegName r, const char *text) {
    int is_a = (r == R_A8 || r == R_A16);
    int want16 = (r == R_A16 || r == R_X16 || r == R_Y16);
    int have16 = is_a ? dia_a16 : dia_i16;
    char msg[160];
    if (r != R_A8 && r != R_A16 && r != R_X8 && r != R_X16 && r != R_Y8 && r != R_Y16) return 0;
    if (want16 == have16) return 0;
    if (dia_auto) {
        if (dia_put(out, n, want16 ? "REP" : "SEP", is_a ? "#$20" : "#$10") < 0) return -1;
        if (is_a) dia_a16 = want16; else dia_i16 = want16;
        return 0;
    }
    sprintf(msg, "%s is %d-bit but the %c flag says %d-bit here (use %s, or rep/sep, or .%c%d, or .autowidth on)",
            r == R_A16 ? "ax" : r == R_A8 ? "al" : r == R_X16 ? "si" : r == R_X8 ? "sil" : r == R_Y16 ? "di" : "dil",
            want16 ? 16 : 8, is_a ? 'M' : 'X', have16 ? 16 : 8,
            r == R_A16 ? "al" : r == R_A8 ? "ax" : r == R_X16 ? "sil" : r == R_X8 ? "si" : r == R_Y16 ? "dil" : "di", is_a ? 'a' : 'i', want16 ? 16 : 8);
    dia_err(msg, text);
    return -1;
}

/* REP/SEP #imm seen by the native assembler (from any dialect): follow the flags */
static void dia_note_flags(int is_rep, uint32_t mask) {
    if (mask & 0x20) dia_a16 = is_rep ? 1 : 0;
    if (mask & 0x10) dia_i16 = is_rep ? 1 : 0;
}

/* ---- the mnemonics ---- */

typedef struct { const char *x86; const char *nat; } DiaMap;

static const DiaMap dia_implied[] = {
    {"nop", "NOP"}, {"hlt", "HLT"}, {"ret", "RTS"}, {"retf", "RTL"}, {"lret", "RTL"}, {"iret", "RTI"},
    {"clc", "CLC"}, {"stc", "SEC"}, {"cld", "CLD"}, {"std", "SED"},
    {"cli", "SEI"}, {"sti", "CLI"},          /* x86 spells "interrupts off" cli: SEI here */
    {"clv", "CLV"}, {"pushf", "PHP"}, {"popf", "PLP"}, {"wai", "WAI"}, {"lpend", "LPEND"},
    {NULL, NULL}
};

static const DiaMap dia_alu[] = {
    {"adc", "ADC"}, {"sbb", "SBC"}, {"and", "AND"}, {"or", "ORA"}, {"xor", "XOR"}, {"cmp", "CMP"}, {"test", "BIT"},
    {NULL, NULL}
};

static const DiaMap dia_jcc[] = {
    {"je", "BEQ"}, {"jz", "BEQ"}, {"jne", "BNE"}, {"jnz", "BNE"},
    {"jc", "BCS"}, {"jb", "BCS"}, {"jnae", "BCS"}, {"jnc", "BCC"}, {"jae", "BCC"}, {"jnb", "BCC"},
    {"js", "BMI"}, {"jns", "BPL"}, {"jo", "BVS"}, {"jno", "BVC"}, {"jge", "BGE"}, {"jnl", "BGE"},
    {NULL, NULL}
};

/* native mnemonics whose operand is an immediate, so a bare number in a dialect is #number */
static const char *const dia_imm_native[] = { "REP", "SEP", "COP", "INT", "SWI", "BRK", "SDB", "LOOP", "PUSH", NULL };

static const DiaMap *dia_find(const DiaMap *t, const char *mn) {
    for (; t->x86; t++) if (strcmp(t->x86, mn) == 0) return t;
    return NULL;
}

static int dia_is_imm_native(const char *up) {
    int i;
    for (i = 0; dia_imm_native[i]; i++) if (strcmp(dia_imm_native[i], up) == 0) return 1;
    return 0;
}

/* a data operand (not a register) in the native spelling, with the # for an immediate */
static int dia_data(const Opd *o, char *out, const char *text) {
    if (o->kind == K_IMM) { sprintf(out, "#%s", o->val); return 0; }
    if (o->kind == K_MEM) return dia_native_mem(o, out, text);
    dia_err("a register cannot be this operand", text);
    return -1;
}

static int dia_isreg(const Opd *o, RegName a, RegName b) {
    return o->kind == K_REG && (o->reg == a || o->reg == b);
}

/* mn: lower case, Intel names. ops[0] is the destination (AT&T has been reversed). */
static int dia_x86(const char *mn, Opd *ops, int n, char out[][MAX_LINE], int *nout, const char *text) {
    char s[2 * MAX_LINE];
    const DiaMap *m;
    char up[16];
    size_t i;

    *nout = 0;
    /* ---- implied ---- */
    if ((m = dia_find(dia_implied, mn)) != NULL) {
        if (n) { dia_err("this instruction takes no operand", text); return -1; }
        return dia_put(out, nout, m->nat, NULL);
    }
    /* ---- mov ---- */
    if (strcmp(mn, "mov") == 0) {
        const Opd *d, *r;
        if (n != 2) { dia_err("mov needs two operands", text); return -1; }
        d = &ops[0]; r = &ops[1];
        if (d->kind == K_REG) {
            const char *ld = NULL;
            if (d->reg == R_A8 || d->reg == R_A16) ld = "LDA";
            else if (d->reg == R_X8 || d->reg == R_X16) ld = "LDX";
            else if (d->reg == R_Y8 || d->reg == R_Y16) ld = "LDY";
            if (ld && r->kind != K_REG) {
                if (dia_width(out, nout, d->reg, text) < 0 || dia_data(r, s, text) < 0) return -1;
                return dia_put(out, nout, ld, s);
            }
            if (r->kind == K_REG) {
                RegName a = d->reg, b = r->reg;
                int a_a = (a == R_A8 || a == R_A16), a_x = (a == R_X8 || a == R_X16), a_y = (a == R_Y8 || a == R_Y16);
                int b_a = (b == R_A8 || b == R_A16), b_x = (b == R_X8 || b == R_X16), b_y = (b == R_Y8 || b == R_Y16);
                if (a_x && b_a) return dia_put(out, nout, "TAX", NULL);
                if (a_y && b_a) return dia_put(out, nout, "TAY", NULL);
                if (a_a && b_x) return dia_put(out, nout, "TXA", NULL);
                if (a_a && b_y) return dia_put(out, nout, "TYA", NULL);
                if (a_y && b_x) return dia_put(out, nout, "TXY", NULL);
                if (a_x && b_y) return dia_put(out, nout, "TYX", NULL);
                if (a == R_D && b_a) return dia_put(out, nout, "TCD", NULL);
                if (a_a && b == R_D) return dia_put(out, nout, "TDC", NULL);
                if (a == R_SP && b_a) return dia_put(out, nout, "TCS", NULL);
                if (a_a && b == R_SP) return dia_put(out, nout, "TSC", NULL);
                dia_err("there is no such register transfer (the CPU has TAX TAY TXA TYA TXY TYX TCD TDC TCS TSC)", text);
                return -1;
            }
            if (d->reg == R_DB && r->kind == K_IMM) { sprintf(s, "#%s", r->val); return dia_put(out, nout, "SDB", s); }
            dia_err("cannot move into this register like this (ds takes an immediate: mov ds, 0x80)", text);
            return -1;
        }
        if (d->kind == K_MEM) {
            const char *st = NULL;
            if (r->kind == K_REG) {
                if (r->reg == R_A8 || r->reg == R_A16) st = "STA";
                else if (r->reg == R_X8 || r->reg == R_X16) st = "STX";
                else if (r->reg == R_Y8 || r->reg == R_Y16) st = "STY";
                if (!st) { dia_err("only ax, si and di can be stored", text); return -1; }
                if (dia_width(out, nout, r->reg, text) < 0 || dia_native_mem(d, s, text) < 0) return -1;
                return dia_put(out, nout, st, s);
            }
            if (r->kind == K_IMM) {
                uint32_t v; char t[MAX_LINE];
                if (!dia_value(r->val, &v, t) || v != 0) { dia_err("the only constant that can be stored to memory is 0 (STZ)", text); return -1; }
                if (dia_native_mem(d, s, text) < 0) return -1;
                return dia_put(out, nout, "STZ", s);
            }
            dia_err("memory to memory moves do not exist", text);
            return -1;
        }
        dia_err("bad mov", text);
        return -1;
    }
    /* ---- add / sub: the carry set up first ---- */
    if (strcmp(mn, "add") == 0 || strcmp(mn, "sub") == 0) {
        int add = mn[0] == 'a';
        if (n != 2 || !dia_isreg(&ops[0], R_A8, R_A16)) { dia_err("add/sub take ax or al first", text); return -1; }
        if (dia_width(out, nout, ops[0].reg, text) < 0 || dia_data(&ops[1], s, text) < 0) return -1;
        if (dia_put(out, nout, add ? "CLC" : "SEC", NULL) < 0) return -1;
        return dia_put(out, nout, add ? "ADC" : "SBC", s);
    }
    /* ---- ALU: ax, source ---- */
    if ((m = dia_find(dia_alu, mn)) != NULL) {
        if (n != 2 || ops[0].kind != K_REG) { dia_err("this takes a register first", text); return -1; }
        if (ops[0].reg == R_A8 || ops[0].reg == R_A16) {
            if (dia_width(out, nout, ops[0].reg, text) < 0 || dia_data(&ops[1], s, text) < 0) return -1;
            return dia_put(out, nout, m->nat, s);
        }
        if (strcmp(mn, "cmp") == 0 && (ops[0].reg == R_X8 || ops[0].reg == R_X16 || ops[0].reg == R_Y8 || ops[0].reg == R_Y16)) {
            if (dia_width(out, nout, ops[0].reg, text) < 0 || dia_data(&ops[1], s, text) < 0) return -1;
            return dia_put(out, nout, (ops[0].reg == R_X8 || ops[0].reg == R_X16) ? "CPX" : "CPY", s);
        }
        dia_err("only ax (and si/di for cmp) can be the destination", text);
        return -1;
    }
    /* ---- inc / dec ---- */
    if (strcmp(mn, "inc") == 0 || strcmp(mn, "dec") == 0) {
        int inc = mn[0] == 'i';
        if (n != 1) { dia_err("inc/dec take one operand", text); return -1; }
        if (ops[0].kind == K_REG) {
            RegName r = ops[0].reg;
            if (r == R_A8 || r == R_A16) { if (dia_width(out, nout, r, text) < 0) return -1; return dia_put(out, nout, inc ? "INC" : "DEC", "A"); }
            if (r == R_X8 || r == R_X16) { if (dia_width(out, nout, r, text) < 0) return -1; return dia_put(out, nout, inc ? "INX" : "DEX", NULL); }
            if (r == R_Y8 || r == R_Y16) { if (dia_width(out, nout, r, text) < 0) return -1; return dia_put(out, nout, inc ? "INY" : "DEY", NULL); }
            dia_err("only ax, si and di can be counted", text);
            return -1;
        }
        if (ops[0].kind != K_MEM || dia_native_mem(&ops[0], s, text) < 0) return -1;
        return dia_put(out, nout, inc ? "INC" : "DEC", s);
    }
    /* ---- shifts and rotates (by one) ---- */
    if (strcmp(mn, "shl") == 0 || strcmp(mn, "shr") == 0 || strcmp(mn, "rol") == 0 || strcmp(mn, "ror") == 0 || strcmp(mn, "rcl") == 0) {
        const char *nat = strcmp(mn, "shl") == 0 ? "ASL" : strcmp(mn, "shr") == 0 ? "LSR" : strcmp(mn, "rol") == 0 ? "ROL" : strcmp(mn, "ror") == 0 ? "ROR" : "RCL";
        if (n == 2) {
            uint32_t v; char t[MAX_LINE];
            if (ops[1].kind != K_IMM || !dia_value(ops[1].val, &v, t) || v != 1) { dia_err("this CPU shifts and rotates by exactly 1", text); return -1; }
        } else if (n != 1) { dia_err("a shift takes an operand and optionally ,1", text); return -1; }
        if (ops[0].kind == K_REG) {
            RegName r = ops[0].reg;
            if (r == R_A8 || r == R_A16) { if (dia_width(out, nout, r, text) < 0) return -1; return dia_put(out, nout, nat, "A"); }
            if ((r == R_X8 || r == R_X16 || r == R_Y8 || r == R_Y16) && (mn[1] == 'h')) {
                if (dia_width(out, nout, r, text) < 0) return -1;
                sprintf(s, "%c", (r == R_X8 || r == R_X16) ? 'X' : 'Y');
                return dia_put(out, nout, mn[2] == 'l' ? "SHL" : "SHR", s);
            }
            dia_err("this register cannot be shifted that way", text);
            return -1;
        }
        if (strcmp(mn, "rcl") == 0) { dia_err("rcl only exists on ax", text); return -1; }
        if (ops[0].kind != K_MEM || dia_native_mem(&ops[0], s, text) < 0) return -1;
        return dia_put(out, nout, nat, s);
    }
    /* ---- push / pop ---- */
    if (strcmp(mn, "push") == 0) {
        if (n != 1) { dia_err("push takes one operand", text); return -1; }
        if (ops[0].kind == K_REG) {
            switch (ops[0].reg) {
            case R_A8: case R_A16: if (dia_width(out, nout, ops[0].reg, text) < 0) return -1; return dia_put(out, nout, "PHA", NULL);
            case R_X8: case R_X16: if (dia_width(out, nout, ops[0].reg, text) < 0) return -1; return dia_put(out, nout, "PHX", NULL);
            case R_Y8: case R_Y16: if (dia_width(out, nout, ops[0].reg, text) < 0) return -1; return dia_put(out, nout, "PHY", NULL);
            case R_D: return dia_put(out, nout, "PHD", NULL);
            case R_DB: return dia_put(out, nout, "PHB", NULL);
            case R_PB: return dia_put(out, nout, "PHK", NULL);
            default: dia_err("sp cannot be pushed", text); return -1;
            }
        }
        if (ops[0].kind == K_IMM) { sprintf(s, "#%s", ops[0].val); return dia_put(out, nout, "PUSH", s); }
        if (ops[0].kind == K_MEM && ops[0].space == S_DP && !ops[0].ptr && !ops[0].idx && !ops[0].far_) {
            ops[0].ptr = 1;
            if (dia_native_mem(&ops[0], s, text) < 0) return -1;
            return dia_put(out, nout, "PEI", s);
        }
        dia_err("push takes a register, a constant, or a direct page word [bp+n] (PEI)", text);
        return -1;
    }
    if (strcmp(mn, "pop") == 0) {
        if (n != 1 || ops[0].kind != K_REG) { dia_err("pop takes a register", text); return -1; }
        if (ops[0].reg == R_A8 || ops[0].reg == R_A16) { if (dia_width(out, nout, ops[0].reg, text) < 0) return -1; return dia_put(out, nout, "PLA", NULL); }
        dia_err("this CPU can pop only ax (PLA) and the flags (popf): there is no PLX, PLY, PLD or PLB", text);
        return -1;
    }
    /* ---- jumps and calls ---- */
    if (strcmp(mn, "jmp") == 0 || strcmp(mn, "ljmp") == 0 || strcmp(mn, "call") == 0 || strcmp(mn, "lcall") == 0) {
        int is_jmp = mn[strlen(mn) - 1] == 'p';
        int far_ = (mn[0] == 'l');
        if (n != 1) { dia_err("a jump takes one target", text); return -1; }
        if (ops[0].far_) far_ = 1;
        if (ops[0].kind == K_IMM) {
            if (is_jmp) return dia_put(out, nout, far_ ? "JML" : "BRA", ops[0].val);
            return dia_put(out, nout, far_ ? "CALL" : "JSR", ops[0].val);
        }
        if (ops[0].kind == K_MEM) {
            /* [table+si] after a jump is a pointer read, the way x86 means it */
            ops[0].ptr = 1;
            if (far_) ops[0].far_ = 1;   /* ljmp, or "jmp far" */
            if (dia_native_mem(&ops[0], s, text) < 0) return -1;
            if (!is_jmp && far_) { dia_err("there is no indirect far call", text); return -1; }
            return dia_put(out, nout, is_jmp ? "JMP" : "JSR", s);
        }
        dia_err("a jump target is a label, a number, or a [pointer]", text);
        return -1;
    }
    if ((m = dia_find(dia_jcc, mn)) != NULL) {
        if (n != 1 || ops[0].kind != K_IMM) { dia_err("a conditional jump takes a label", text); return -1; }
        return dia_put(out, nout, m->nat, ops[0].val);
    }
    /* ---- native mnemonics, with the operand in this dialect's syntax ---- */
    for (i = 0; mn[i] && i < sizeof(up) - 1; i++) up[i] = (char)toupper((unsigned char)mn[i]);
    up[i] = '\0';
    if (n == 0) return dia_put(out, nout, up, NULL);
    if (n == 1 && ops[0].kind == K_IMM) {
        if (dia_is_imm_native(up)) sprintf(s, "#%s", ops[0].val); else strcpy(s, ops[0].val);
        return dia_put(out, nout, up, s);
    }
    if (n == 1 && ops[0].kind == K_MEM) {
        if (dia_native_mem(&ops[0], s, text) < 0) return -1;
        return dia_put(out, nout, up, s);
    }
    if (n == 2 && ops[0].kind == K_IMM && ops[1].kind == K_IMM) {
        sprintf(s, "%s,%s", ops[0].val, ops[1].val);   /* MVN / MVP srcbank,destbank */
        return dia_put(out, nout, up, s);
    }
    dia_err("cannot translate this instruction (use n.<native mnemonic> to write it in the native syntax)", text);
    return -1;
}

/* is mn (lower case) one the dialects spell themselves? (AT&T may drop a b/w/l suffix from these) */
static int dia_known(const char *mn) {
    static const char *const extra[] = { "mov", "add", "sub", "inc", "dec", "shl", "shr", "rol", "ror", "rcl", "push", "pop",
                                         "jmp", "ljmp", "call", "lcall", NULL };
    int i;
    if (dia_find(dia_implied, mn) || dia_find(dia_alu, mn) || dia_find(dia_jcc, mn)) return 1;
    for (i = 0; extra[i]; i++) if (strcmp(extra[i], mn) == 0) return 1;
    return 0;
}

/* ---- the clean dialect: native mnemonics, z: a: f: spell the address size ---- */

static int dia_clean(const char *mn, const char *args, char out[][MAX_LINE], int *nout) {
    char up[16];
    char o[2 * MAX_LINE];
    char *p;
    size_t i;

    *nout = 0;
    for (i = 0; mn[i] && i < sizeof(up) - 1; i++) up[i] = (char)toupper((unsigned char)mn[i]);
    up[i] = '\0';
    strncpy(o, args, MAX_LINE - 1);
    o[MAX_LINE - 1] = '\0';
    dia_trim(o);

    /* jmp is the near jump (PB:addr). The native JMP goes through DB, which is a trap; jml is the far one and jmp (ptr) stays. */
    if (strcmp(up, "JMP") == 0 && o[0] && o[0] != '(' && o[0] != '[' && o[0] != '!') strcpy(up, "BRA");

    /* size prefixes anywhere in the operand */
    {
        char r[MAX_LINE];
        size_t k = 0;
        int lead = 0, z = 0, a = 0, f = 0;
        p = o;
        while (*p && k < MAX_LINE - 3) {
            if ((p[0] == 'z' || p[0] == 'Z') && p[1] == ':') { z = 1; p += 2; continue; }
            if ((p[0] == 'a' || p[0] == 'A') && p[1] == ':') { a = 1; p += 2; continue; }
            if ((p[0] == 'f' || p[0] == 'F') && p[1] == ':') { f = 1; p += 2; continue; }
            r[k++] = *p++;
        }
        r[k] = '\0';
        if (z + a + f > 1) { dia_err("one of z: a: f: per operand", args); return -1; }
        if (a) { sprintf(o, "!%s", r); lead = 1; }
        else if (f) { sprintf(o, ">%s", r); lead = 1; }
        else if (z) { strcpy(o, r); lead = 1; }
        else strcpy(o, r);
        if (z) {
            /* must really be direct page: a number 0-255 */
            uint32_t v; char t[MAX_LINE], *q;
            strcpy(t, o);
            q = strchr(t, ',');
            if (q) *q = '\0';
            q = t;
            while (*q == '(' || *q == '[') q++;
            { char *e = q + strlen(q); while (e > q && (e[-1] == ')' || e[-1] == ']')) *--e = '\0'; }
            if (!parse_number(q, &v) && find_equate(q) < 0) { dia_err("z: needs a number 0-255", args); return -1; }
            if (find_equate(q) >= 0) v = equates[find_equate(q)].value;
            if (v > 0xFF) { dia_err("z: needs a number 0-255", args); return -1; }
        }
        /* an unprefixed small number that is a plain address is absolute, never direct page */
        if (!lead) {
            uint32_t v; char t[MAX_LINE], *q;
            strcpy(t, o);
            q = strchr(t, ',');
            if (q) {
                if (!(q[1] == 'X' || q[1] == 'x' || q[1] == 'Y' || q[1] == 'y') || q[2]) q = NULL;   /* ,S and the like stay as they are */
                else *q = '\0';
            }
            if (o[0] && o[0] != '#' && o[0] != '(' && o[0] != '[' && !(strchr(o, ',') && !q)
                && strcmp(up, "BRA") != 0 && strcmp(up, "JML") != 0 && strcmp(up, "JSR") != 0 && strcmp(up, "BRL") != 0 && strcmp(up, "PER") != 0
                && strcmp(up, "MVN") != 0 && strcmp(up, "MVP") != 0 && up[0] != 'B' && strcmp(up, "CALL") != 0 && strcmp(up, "PEA") != 0
                && (parse_number(t, &v) ? v <= 0xFF : (find_equate(t) >= 0 && equates[find_equate(t)].value <= 0xFF))) {
                memmove(o + 1, o, strlen(o) + 1);   /* o holds at most MAX_LINE characters here */
                o[0] = '!';
            }
        }
    }
    return dia_put(out, nout, up, o);
}

/* ---- one source line in a dialect ---- */

static int dia_is_ident(char c) { return isalnum((unsigned char)c) || c == '_' || c == '.'; }

/* Translates and assembles one line. Returns assemble_line's result. line is clobbered. */
static int dia_assemble_line(char *line) {
    char buf[MAX_LINE];
    char label[MAX_LINE];
    char out[DIA_MAXOUT][MAX_LINE];
    char mn[32];
    char *p, *c, *parts[4];
    int nout = 0, k, rc, npar;
    Opd ops[3];
    size_t n;
    char argtext[MAX_LINE];

    strncpy(buf, line, MAX_LINE - 1);
    buf[MAX_LINE - 1] = '\0';
    /* comments: ';' everywhere, '#' too in AT&T (where an immediate is written $) */
    c = strchr(buf, ';');
    if (c) *c = '\0';
    if (dia_current == DIA_ATT) {
        c = strchr(buf, '#');
        if (c && (c == buf || isspace((unsigned char)c[-1]))) *c = '\0';
    }
    dia_trim(buf);
    if (!buf[0]) return 0;

    /* an optional "label:" in front */
    label[0] = '\0';
    p = buf;
    if (isalpha((unsigned char)*p) || *p == '_' || *p == '.') {
        char *q = p;
        while (dia_is_ident(*q)) q++;
        if (*q == ':' && (q[1] == '\0' || isspace((unsigned char)q[1]))) {
            n = (size_t)(q - p);
            memcpy(label, p, n);
            label[n] = ':';
            label[n + 1] = '\0';
            p = q + 1;
            while (*p && isspace((unsigned char)*p)) p++;
        }
    }
    if (!*p) {
        strcpy(out[0], label);
        nout = 1;
    } else if (*p == '.') {
        /* a directive is the native assembler's own (.org .byte .syntax ...) */
        strcpy(out[0], p);
        nout = 1;
    } else {
        /* mnemonic, operands */
        n = 0;
        while (*p && !isspace((unsigned char)*p) && n < sizeof(mn) - 1) mn[n++] = *p++;
        mn[n] = '\0';
        dia_lower(mn);
        while (*p && isspace((unsigned char)*p)) p++;
        strcpy(argtext, p);
        if (mn[0] == 'n' && mn[1] == '.') {
            /* n.<native mnemonic>: the rest of the line is native */
            for (k = 0; mn[2 + k]; k++) mn[2 + k] = (char)toupper((unsigned char)mn[2 + k]);
            if (strlen(mn) + strlen(argtext) + 2 > MAX_LINE - 1) { error("the line is too long"); return -1; }
            strcpy(out[0], mn + 2);
            if (argtext[0]) { strcat(out[0], " "); strcat(out[0], argtext); }
            nout = 1;
        } else if (dia_current == DIA_CLEAN) {
            if (dia_clean(mn, argtext, out, &nout) < 0) return -1;
        } else {
            char ops_s[MAX_LINE];
            strcpy(ops_s, argtext);
            npar = dia_split(ops_s, parts, 3);
            if (npar < 0) { dia_err("too many operands", line); return -1; }
            for (k = 0; k < npar; k++) {
                if (dia_current == DIA_INTEL ? dia_parse_intel(parts[k], &ops[k]) < 0 : dia_parse_att(parts[k], &ops[k]) < 0) return -1;
            }
            if (dia_current == DIA_ATT) {
                /* source first, destination last: Intel order is the other way round */
                if (npar == 2 && !(ops[0].kind == K_IMM && ops[1].kind == K_IMM)) { Opd t = ops[0]; ops[0] = ops[1]; ops[1] = t; }   /* (mvn $80,$81 stays in the native order) */
                if (!dia_known(mn)) {
                    /* movw, addb, pushl ...: drop a size suffix */
                    size_t l = strlen(mn);
                    char sfx = mn[l - 1];
                    if (l > 2 && (sfx == 'b' || sfx == 'w' || sfx == 'l')) {
                        mn[l - 1] = '\0';
                        if (!dia_known(mn)) mn[l - 1] = sfx;
                    }
                }
                /* a bare label after a jump is the target, not a memory operand (a * makes it a pointer) */
                if (npar == 1 && ops[0].kind == K_MEM && !ops[0].ptr && ops[0].space == S_ABS && !ops[0].idx
                    && (strcmp(mn, "jmp") == 0 || strcmp(mn, "ljmp") == 0 || strcmp(mn, "call") == 0 || strcmp(mn, "lcall") == 0 || dia_find(dia_jcc, mn))) {
                    ops[0].kind = K_IMM;
                }
            }
            if (dia_x86(mn, ops, npar, out, &nout, line) < 0) return -1;
        }
        if (label[0] && nout > 0) {
            /* the label goes on the first line */
            char tmp[2 * MAX_LINE];
            sprintf(tmp, "%s %s", label, out[0]);
            if (strlen(tmp) > MAX_LINE - 1) { error("the line is too long"); return -1; }
            strcpy(out[0], tmp);
        }
    }
    for (k = 0; k < nout; k++) {
        char one[MAX_LINE];
        strcpy(one, out[k]);
        dia_busy = 1;
        rc = assemble_line(one);
        dia_busy = 0;
        if (rc < 0) return rc;
    }
    return 0;
}

#endif
