#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "compat.h"

#define MAX_LABELS 256
#define MAX_LINE 512
#define MAX_TOKENS 10

typedef struct {
    char name[64];
    uint16_t address;
} Label;

static Label labels[MAX_LABELS];
static int label_count = 0;
static uint16_t current_address = 0;
static uint16_t* instructions = NULL;
static long instruction_count = 0;

/* .ORG state: the first .ORG in a file sets origin_base (the address the
 * assembled file's byte 0 corresponds to once loaded) with no padding -
 * this program's own bytes always start at file offset 0 regardless of
 * where the loader eventually places them. Any *later* .ORG pads with
 * zero words up to the requested address, measured from origin_base -
 * this is how a fixed-address data table (e.g. a sine table) can follow
 * code of unpredictable length within the same loaded blob. */
static int origin_set = 0;
static uint16_t origin_base = 0;

/* .DB/.BYTE state: bytes are packed two-to-a-word (big-endian, matching
 * how real instructions are written) since the output format has no
 * notion of a lone byte. An odd trailing byte is flushed (zero-padded)
 * at end of file. */
static int db_pending = 0;
static uint16_t db_pending_byte = 0;

/* Token parsing */
static char* tokens[MAX_TOKENS];
static int token_count = 0;

static int current_line_num = 0;
static const char* current_file = "";   /* file the line being assembled came from (.include aware) */
static int warning_count = 0;
static int final_pass = 0;   /* set for pass 2 so each warning prints once */

void error(const char* msg, int line) {
    if (current_file[0])
        fprintf(stderr, "Error in %s on line %d: %s\n", current_file, line, msg);
    else
        fprintf(stderr, "Error on line %d: %s\n", line, msg);
    exit(1);
}

/* R2-R127 as an ALU destination: accepted, but nothing can read the result
 * back, so shout about it - it is easy to mistake for a real register. */
static void warn_scratch_register(int reg, int line) {
    if (!final_pass) return;
    warning_count++;
    fprintf(stderr,
        "\n"
        "*********************************************************************\n"
        "*** WARNING (line %d): R%d IS NOT A REAL REGISTER!\n"
        "*** The APU has exactly TWO registers: X and Y.\n"
        "*** R2-R127 are DEBUG SCRATCH slots only: the result is stored where a\n"
        "*** debugger can inspect it, but NO INSTRUCTION CAN READ IT BACK, so a\n"
        "*** program can never use the value. Write to X, Y or memory instead.\n"
        "*********************************************************************\n"
        "\n", line, reg);
}

void trim(char* str) {
    char* start;
    int len;

    start = str;
    while (isspace(*start)) start++;
    if (start != str) memmove(str, start, strlen(start) + 1);

    len = (int)strlen(str);
    while (len > 0 && isspace(str[len - 1])) {
        str[--len] = '\0';
    }
}

void tokenize(char* line) {
    char* token;

    token_count = 0;
    token = strtok(line, " \t,");
    while (token && token_count < MAX_TOKENS) {
        tokens[token_count++] = token;
        token = strtok(NULL, " \t,");
    }
}

int is_label_def(const char* str) {
    int len = (int)strlen(str);
    return len > 0 && str[len - 1] == ':';
}

void add_label(const char* name, uint16_t address) {
    size_t len = strlen(name);

    if (label_count >= MAX_LABELS) {
        fprintf(stderr, "Too many labels\n");
        exit(1);
    }

    /* Remove trailing colon if present */
    if (len > 0 && name[len - 1] == ':') len--;

    /* A longer name used to be cut to 63 chars, which can make two labels alias. */
    if (len >= sizeof(labels[label_count].name)) {
        error("label name too long", current_line_num);
    }
    memcpy(labels[label_count].name, name, len);
    labels[label_count].name[len] = '\0';

    labels[label_count].address = address;
    label_count++;
}

int find_label(const char* name) {
    int i;
    for (i = 0; i < label_count; i++) {
        if (strcmp(labels[i].name, name) == 0) {
            return labels[i].address;
        }
    }
    return -1;
}

int parse_number(const char* str) {
    const char* digits = str;
    char* end;
    int base = 10;
    long value;

    if (str[0] == '$') {
        base = 16; digits = str + 1;
    } else if (str[0] == '0' && (str[1] == 'x' || str[1] == 'X')) {
        base = 16; digits = str + 2;
    } else if (str[0] == '0' && (str[1] == 'b' || str[1] == 'B')) {
        base = 2; digits = str + 2;
    }
    value = strtol(digits, &end, base);

    /* Anything that is not wholly a number used to come back as 0 or a prefix of itself, so a misspelt label
     * assembled as address 0. Pass 1 still has to let a forward reference through (the label is not known yet);
     * the final pass has seen every label, so what is left is a mistake. */
    if (end == digits || *end != '\0') {
        if (final_pass) {
            char msg[MAX_LINE + 64];
            sprintf(msg, "'%s' is neither a number nor a known label", str);
            error(msg, current_line_num);
        }
        return 0;
    }
    return (int)value;
}

/* Resolve an operand that names an absolute address: a known label resolves
 * to its address, anything else falls back to a literal number (unchanged
 * behavior for programs that pass raw offsets). Used for JMS/JSR, JNZ/JZ,
 * BEQ/BNE/BLT/BGT, and JMP's absolute 3-arg form - all of which just take
 * the low byte of whatever this returns, matching how those already work
 * with literals (the caller is responsible for RP/page agreement). */
int resolve_address(const char* tok) {
    int lbl = find_label(tok);
    if (lbl >= 0) return lbl;
    return parse_number(tok);
}

/* RP lint. JMS/JSR/JZ/BEQ/BNE/BLT/BGT jump to (RP<<8)|low-byte-of-label, so a
 * label outside the page RP currently names is a silent jump to the wrong
 * place. expect_rp tracks the page the code is *meant* to run under: every
 * SRP sets it, and `.rp $XX` declares it at the top of a routine (use it where
 * control arrives by a jump rather than by falling through an SRP). -1 means
 * unknown (no check). Only the final pass checks, once every label is known. */
static int expect_rp = -1;

int resolve_rp_address(const char* tok) {
    int lbl = find_label(tok);
    if (lbl >= 0) {
        if (final_pass && expect_rp >= 0 && ((lbl >> 8) & 0xFF) != expect_rp) {
            char msg[MAX_LINE + 256];
            sprintf(msg, "label '%s' is in page $%02X but RP is $%02X here "
                         "(SRP $%02X first, or fix the .rp declaration)",
                    tok, (lbl >> 8) & 0xFF, expect_rp, (lbl >> 8) & 0xFF);
            error(msg, current_line_num);
        }
        return lbl;
    }
    return parse_number(tok);
}

/* Resolve a relative-branch operand (CME/CMN/CMG/CML, and JMP's bare/2-arg
 * relative form). If `tok` names a known label, compute the signed
 * word-distance from the instruction currently being assembled to that
 * label (relative to PC *after* this instruction fetches, i.e.
 * current_address + 2 - matches APU::step()'s pc+=2-before-execute order)
 * and report it via *is_label so the caller can validate direction/range.
 * If `tok` isn't a label, return it as a literal word-offset exactly as
 * before (non-negative, *is_label cleared). */
int resolve_relative_distance(const char* tok, int* is_label) {
    int lbl = find_label(tok);
    if (lbl >= 0) {
        *is_label = 1;
        return (lbl - (current_address + 2)) / 2;
    }
    *is_label = 0;
    return parse_number(tok);
}

static int parse_register_raw(const char* str) {
    if (str[0] == 'R' || str[0] == 'r') {
        return parse_number(str + 1);
    } else if (strcmp(str, "X") == 0 || strcmp(str, "x") == 0) {
        return 0;
    } else if (strcmp(str, "Y") == 0 || strcmp(str, "y") == 0) {
        return 1;
    }
    return parse_number(str);
}

/* Register operand in a 1-bit field (every source, and every destination
 * except the ALU result field): only X (R0) and Y (R1) can be encoded. Anything
 * else used to be silently masked with "& 1" into X or Y - reject it. */
int parse_register(const char* str) {
    int reg = parse_register_raw(str);
    if (reg < 0 || reg > 1) {
        char msg[MAX_LINE + 256];
        sprintf(msg, "register '%s' cannot be used here: the APU only has X and Y "
                     "(R2-R127 are accepted only as the result register of "
                     "NOR/AND/ADD/SUB/ADC/SBC, as debug scratch)", str);
        error(msg, current_line_num);
    }
    return reg;
}

/* Result register of NOR/AND/ADD/SUB/ADC/SBC: a 7-bit field in the encoding.
 * R0/R1 are X/Y; R2-R127 are accepted with a loud warning (see above); anything
 * wider would silently wrap through the 7-bit mask, so it is an error. */
int parse_dest_register(const char* str) {
    int reg = parse_register_raw(str);
    if (reg < 0 || reg > 127) {
        char msg[MAX_LINE + 256];
        sprintf(msg, "register '%s' is out of range: R0-R127 only (and only X/Y are real)", str);
        error(msg, current_line_num);
    }
    if (reg > 1) warn_scratch_register(reg, current_line_num);
    return reg;
}

void emit_instruction(uint16_t inst) {
    if (instruction_count >= 16384) {
        fprintf(stderr, "Too many instructions\n");
        exit(1);
    }
    instructions[instruction_count++] = inst;
    current_address += 2;
}

uint16_t encode_instruction(uint8_t opcode, uint16_t operand) {
    return ((opcode & 0x1F) << 11) | (operand & 0x7FF);
}

/* Flush a lone trailing .DB byte (zero-padded into the low byte) at end of
 * file, so an odd-length .DB run doesn't silently drop its last byte. */
void flush_pending_byte(void) {
    if (db_pending) {
        emit_instruction((uint16_t)(db_pending_byte << 8));
        db_pending = 0;
    }
}

static void assemble_include(const char* name, int line_num);

void assemble_line(char* line, int line_num) {
    char* comment;
    const char* mnemonic;
    char upper_mnemonic[64];
    int i;

    current_line_num = line_num;

    /* Remove comments */
    comment = strchr(line, ';');
    if (comment) *comment = '\0';

    trim(line);
    if (strlen(line) == 0) return;

    tokenize(line);
    if (token_count == 0) return;

    /* Check for label definition */
    if (is_label_def(tokens[0])) {
        add_label(tokens[0], current_address);

        /* Check if there's an instruction on the same line */
        if (token_count > 1) {
            /* Shift tokens left */
            for (i = 0; i < token_count - 1; i++) {
                tokens[i] = tokens[i + 1];
            }
            token_count--;
        } else {
            return;
        }
    }

    mnemonic = tokens[0];

    /* Convert to uppercase for comparison */
    strncpy(upper_mnemonic, mnemonic, 63);
    upper_mnemonic[63] = '\0';
    for (i = 0; upper_mnemonic[i]; i++) {
        upper_mnemonic[i] = (char)toupper((unsigned char)upper_mnemonic[i]);
    }

    /* Directives */

    if (strcmp(upper_mnemonic, ".ORG") == 0) {
        if (token_count >= 2) {
            long addr = parse_number(tokens[1]);
            if (!origin_set) {
                origin_set = 1;
                origin_base = (uint16_t)addr;
                current_address = (uint16_t)addr;
            } else {
                if (addr < current_address) {
                    error(".ORG cannot move backward (would overlap already-assembled bytes)", line_num);
                }
                if ((addr - current_address) & 1) {
                    error(".ORG target must be word-aligned (APU instructions/data are 2 bytes)", line_num);
                }
                while (current_address < addr) {
                    emit_instruction(0);
                }
            }
        }
        return;
    }
    else if (strcmp(upper_mnemonic, ".RP") == 0) {
        /* .rp $XX: declare the page RP holds from here on (see resolve_rp_address) */
        if (token_count >= 2) expect_rp = parse_number(tokens[1]) & 0xFF;
        return;
    }
    else if (strcmp(upper_mnemonic, ".INCLUDE") == 0) {
        if (token_count >= 2) assemble_include(tokens[1], line_num);
        return;
    }
    else if (strcmp(upper_mnemonic, ".DB") == 0 || strcmp(upper_mnemonic, ".BYTE") == 0 ||
             strcmp(upper_mnemonic, ".DBH") == 0) {
        /* A value may name a label: .db gives its low byte and .dbh its high
         * byte, which is how a jump table is built (low-byte table + page
         * table, dispatched with JMX/JSX where Y:X is the target). */
        int high = (upper_mnemonic[3] == 'H');
        for (i = 1; i < token_count; i++) {
            int lbl = find_label(tokens[i]);
            int full = (lbl >= 0 ? lbl : parse_number(tokens[i]));
            int val = (high && lbl >= 0 ? (full >> 8) : full) & 0xFF;
            if (!db_pending) {
                db_pending_byte = (uint16_t)val;
                db_pending = 1;
            } else {
                emit_instruction((uint16_t)((db_pending_byte << 8) | (uint16_t)val));
                db_pending = 0;
            }
        }
        return;
    }

    /* Instruction encoding */

    if (strcmp(upper_mnemonic, "NOP") == 0) {
        uint16_t stall = (token_count > 1) ? (uint16_t)parse_number(tokens[1]) : 0;
        emit_instruction(encode_instruction(0x00, stall));
    }
    else if (strcmp(upper_mnemonic, "JMP") == 0) {
        /* Real encoding (APU::execJMP, apu.cpp): direction=bit9, mode=bit8,
         * offset=bits7-0 - not the doc's D=bit10/M=bit9/fixed-0=bit8 (off by
         * one bit; bit10 is unused dead weight in real hardware). Relative
         * is only taken when bits9-8 are both 0, which also means the
         * "backward" direction (bit9=1, bit8=0) is unreachable - that
         * combination decodes as absolute-BIOS instead. So: bare "JMP $ZZ"
         * is a forward-only relative jump (bits9-8=00); "JMP D, M, $ZZ"
         * (doc-style 3-arg form) selects absolute addressing via M
         * (0=$80ZZ BIOS, 1=$RPZZ) - D is accepted for doc compatibility but
         * has no reachable effect and is ignored, matching real hardware. */
        if (token_count >= 4) {
            int mode = parse_number(tokens[2]);
            int addr = resolve_address(tokens[3]);
            if (mode) {
                emit_instruction(encode_instruction(0x01, 0x100 | (addr & 0xFF)));  /* $RPZZ */
            } else {
                emit_instruction(encode_instruction(0x01, 0x200 | (addr & 0xFF)));  /* $80ZZ (BIOS) */
            }
        } else if (token_count >= 2) {
            /* Bare relative form: if the operand names a label, compute the
             * actual word-distance and require it to be forward (the real
             * hardware's backward-relative encoding is unreachable - see the
             * comment above). A plain literal is passed through unchanged. */
            int is_label = 0;
            int dist = resolve_relative_distance(tokens[1], &is_label);
            if (is_label) {
                if (dist < 0) {
                    error("JMP cannot branch backward to this label (real hardware quirk: D=1,M=0 decodes as an absolute BIOS jump instead) - use CMN/CML for backward branches", line_num);
                }
                if (dist > 0xFF) {
                    error("JMP target out of range (max 255 words forward)", line_num);
                }
            }
            emit_instruction(encode_instruction(0x01, dist & 0xFF));
        }
    }
    else if (strcmp(upper_mnemonic, "JNZ") == 0) {
        if (token_count >= 3) {
            int reg = parse_register(tokens[1]);
            int addr = resolve_address(tokens[2]);
            uint16_t operand = ((reg & 1) << 10) | (addr & 0xFF);
            emit_instruction(encode_instruction(0x02, operand));
        }
    }
    else if (strcmp(upper_mnemonic, "JZ") == 0) {
        if (token_count >= 4) {
            /* jz X, Y, $ZZ — test reg X, mode Y, jump to $ZZ */
            int rx   = parse_register(tokens[1]);
            int mode = parse_number(tokens[2]);
            int addr = resolve_address(tokens[3]);
            emit_instruction(encode_instruction(0x02, 0x100 | ((rx&1)<<10) | ((mode&1)<<9) | (addr&0xFF)));
        } else if (token_count >= 3) {
            /* jz X, $ZZ — mode defaults to RP */
            int rx   = parse_register(tokens[1]);
            int addr = resolve_rp_address(tokens[2]);
            emit_instruction(encode_instruction(0x02, 0x100 | ((rx&1)<<10) | 0x200 | (addr&0xFF)));
        }
    }
    else if (strcmp(upper_mnemonic, "SRP") == 0) {
        if (token_count >= 2) {
            int page = parse_number(tokens[1]);
            expect_rp = page & 0xFF;
            emit_instruction(encode_instruction(0x03, page & 0xFF));
        }
    }
    else if (strcmp(upper_mnemonic, "SDP") == 0) {
        if (token_count >= 3) {
            /* sdp b,$XX — set byte b of data pointer, opcode 0x17 */
            int b = parse_number(tokens[1]);
            int value = parse_number(tokens[2]);
            emit_instruction(encode_instruction(0x17, 0x200 | ((b & 1) << 8) | (value & 0xFF)));
        } else if (token_count >= 2) {
            /* sdp $XX — legacy: set DP high byte, opcode 0x03 */
            int page = parse_number(tokens[1]);
            emit_instruction(encode_instruction(0x03, 0x400 | (page & 0xFF)));
        }
    }
    else if (strcmp(upper_mnemonic, "RET")  == 0) { emit_instruction(encode_instruction(0x17, 0x040)); }
    else if (strcmp(upper_mnemonic, "BSP")  == 0) { emit_instruction(encode_instruction(0x17, 0x000)); }
    else if (strcmp(upper_mnemonic, "PUDP") == 0) { emit_instruction(encode_instruction(0x17, 0x041)); }
    else if (strcmp(upper_mnemonic, "PODP") == 0) { emit_instruction(encode_instruction(0x17, 0x042)); }
    else if (strcmp(upper_mnemonic, "PUX")  == 0) { emit_instruction(encode_instruction(0x17, 0x400)); }
    else if (strcmp(upper_mnemonic, "PUY")  == 0) { emit_instruction(encode_instruction(0x17, 0x500)); }
    else if (strcmp(upper_mnemonic, "POX")  == 0) { emit_instruction(encode_instruction(0x17, 0x600)); }
    else if (strcmp(upper_mnemonic, "POY")  == 0) { emit_instruction(encode_instruction(0x17, 0x700)); }
    /* NOR/AND/ADD/SUB (opcodes 0x04-0x07) share one encoding shape:
     * toMem = !(operand & 0x100) in apu.cpp - bit8 CLEAR means "store the
     * word result to dp:$offset (bits7-0)", bit8 SET means "store to
     * register Z (bits6-0)". Same $-prefix-vs-register-name dispatch XOR/CRB
     * already use below to pick between their two forms. */
    else if (strcmp(upper_mnemonic, "NOR") == 0) {
        if (token_count >= 4) {
            int rx = parse_register(tokens[1]);
            int ry = parse_register(tokens[2]);
            char first = tokens[3][0];
            if (first == '$' || first == '0' || (first >= '1' && first <= '9')) {
                int offset = parse_number(tokens[3]);
                emit_instruction(encode_instruction(0x04, ((rx & 1) << 10) | ((ry & 1) << 9) | (offset & 0xFF)));
            } else {
                int rz = parse_dest_register(tokens[3]);
                emit_instruction(encode_instruction(0x04, ((rx & 1) << 10) | ((ry & 1) << 9) | 0x100 | (rz & 0x7F)));
            }
        }
    }
    else if (strcmp(upper_mnemonic, "AND") == 0) {
        if (token_count >= 4) {
            int rx = parse_register(tokens[1]);
            int ry = parse_register(tokens[2]);
            char first = tokens[3][0];
            if (first == '$' || first == '0' || (first >= '1' && first <= '9')) {
                int offset = parse_number(tokens[3]);
                emit_instruction(encode_instruction(0x05, ((rx & 1) << 10) | ((ry & 1) << 9) | (offset & 0xFF)));
            } else {
                int rz = parse_dest_register(tokens[3]);
                emit_instruction(encode_instruction(0x05, ((rx & 1) << 10) | ((ry & 1) << 9) | 0x100 | (rz & 0x7F)));
            }
        }
    }
    else if (strcmp(upper_mnemonic, "ADD") == 0) {
        if (token_count >= 4) {
            int rx = parse_register(tokens[1]);
            int ry = parse_register(tokens[2]);
            char first = tokens[3][0];
            if (first == '$' || first == '0' || (first >= '1' && first <= '9')) {
                int offset = parse_number(tokens[3]);
                emit_instruction(encode_instruction(0x06, ((rx & 1) << 10) | ((ry & 1) << 9) | (offset & 0xFF)));
            } else {
                int rz = parse_dest_register(tokens[3]);
                emit_instruction(encode_instruction(0x06, ((rx & 1) << 10) | ((ry & 1) << 9) | 0x100 | (rz & 0x7F)));
            }
        }
    }
    else if (strcmp(upper_mnemonic, "SUB") == 0) {
        if (token_count >= 4) {
            int rx = parse_register(tokens[1]);
            int ry = parse_register(tokens[2]);
            char first = tokens[3][0];
            if (first == '$' || first == '0' || (first >= '1' && first <= '9')) {
                int offset = parse_number(tokens[3]);
                emit_instruction(encode_instruction(0x07, ((rx & 1) << 10) | ((ry & 1) << 9) | (offset & 0xFF)));
            } else {
                int rz = parse_dest_register(tokens[3]);
                emit_instruction(encode_instruction(0x07, ((rx & 1) << 10) | ((ry & 1) << 9) | 0x100 | (rz & 0x7F)));
            }
        }
    }
    else if (strcmp(upper_mnemonic, "LDA") == 0) {
        if (token_count >= 3) {
            /* lda X/Y, $YY — load immediate (shorthand for SCR) */
            int reg = parse_register(tokens[1]);
            int value = parse_number(tokens[2]);
            uint16_t operand = ((reg & 1) << 10) | (value & 0xFF);
            emit_instruction(encode_instruction(0x0A, operand));
        } else if (token_count >= 2) {
            /* lda X/Y — load (dp:db) into register */
            int reg = parse_register(tokens[1]);
            emit_instruction(encode_instruction(0x09, ((reg & 1) << 10) | 0x000));
        }
    }
    else if (strcmp(upper_mnemonic, "STA") == 0) {
        if (token_count >= 3) {
            /* sta X, $offset — store to DP+offset, opcode 0x08 */
            int reg = parse_register(tokens[1]);
            int offset = parse_number(tokens[2]);
            uint16_t operand = ((reg & 1) << 10) | 0x200 | (offset & 0xFF);
            emit_instruction(encode_instruction(0x08, operand));
        } else if (token_count >= 2) {
            char first = tokens[1][0];
            if (first == 'X' || first == 'x' || first == 'Y' || first == 'y') {
                /* sta X/Y — store register to (dp:db), opcode 0x09 subop 01 */
                int reg = parse_register(tokens[1]);
                emit_instruction(encode_instruction(0x09, ((reg & 1) << 10) | 0x100));
            } else {
                /* sta $XX — store immediate to (dp:db), opcode 0x09 subop 10 */
                int value = parse_number(tokens[1]);
                emit_instruction(encode_instruction(0x09, 0x200 | (value & 0xFF)));
            }
        }
    }
    else if (strcmp(upper_mnemonic, "STR") == 0) {
        if (token_count >= 3) {
            int offset = parse_number(tokens[1]);
            int reg = parse_register(tokens[2]);
            uint16_t operand = ((reg & 1) << 10) | (offset & 0xFF);
            emit_instruction(encode_instruction(0x08, operand));
        }
    }
    else if (strcmp(upper_mnemonic, "SFR") == 0) {
        if (token_count >= 2) {
            int val = parse_number(tokens[1]);
            emit_instruction(encode_instruction(0x0B, 0x100 | ((val & 0xF) << 4)));
        }
    }
    else if (strcmp(upper_mnemonic, "CF") == 0) {
        if (token_count >= 2) {
            int val = parse_number(tokens[1]);
            emit_instruction(encode_instruction(0x0B, 0x200 | ((val & 0xF) << 4)));
        }
    }
    else if (strcmp(upper_mnemonic, "SF") == 0) {
        if (token_count >= 2) {
            int val = parse_number(tokens[1]);
            emit_instruction(encode_instruction(0x0B, 0x300 | ((val & 0xF) << 4)));
        }
    }
    else if (strcmp(upper_mnemonic, "STF") == 0) {
        if (token_count >= 2) {
            int reg = parse_register(tokens[1]);
            emit_instruction(encode_instruction(0x0B, 0x400 | ((reg & 1) << 8)));
        }
    }
    else if (strcmp(upper_mnemonic, "SCR") == 0) {
        if (token_count >= 3) {
            int reg = parse_register(tokens[1]);
            int value = parse_number(tokens[2]);
            uint16_t operand = ((reg & 1) << 10) | (value & 0xFF);
            emit_instruction(encode_instruction(0x0A, operand));
        }
    }
    else if (strcmp(upper_mnemonic, "ZOR") == 0) {
        if (token_count >= 2) {
            int reg = parse_register(tokens[1]);
            emit_instruction(encode_instruction(0x0C, 0x080 | (reg & 0x3F)));
        }
    }
    else if (strcmp(upper_mnemonic, "ZOA") == 0) {
        if (token_count >= 2) {
            if (strcmp(tokens[1], "DP") == 0 || strcmp(tokens[1], "dp") == 0) {
                emit_instruction(encode_instruction(0x0C, 0x300));
            } else {
                int offset = parse_number(tokens[1]);
                emit_instruction(encode_instruction(0x0C, 0x200 | (offset & 0xFF)));
            }
        }
    }
    else if (strcmp(upper_mnemonic, "LST") == 0) {
        if (token_count >= 3) {
            int loopId = parse_number(tokens[1]);
            int count = parse_number(tokens[2]);
            uint16_t operand = ((loopId & 0x0F) << 6) | (count & 0x3F);
            emit_instruction(encode_instruction(0x0D, operand));
        }
    }
    else if (strcmp(upper_mnemonic, "LFN") == 0) {
        if (token_count >= 2) {
            int loopId = parse_number(tokens[1]);
            uint16_t operand = 0x400 | ((loopId & 0x0F) << 6);
            emit_instruction(encode_instruction(0x0D, operand));
        }
    }
    else if (strcmp(upper_mnemonic, "BRT") == 0) {
        /* brt $WW - break from the highest-ID active loop, resuming at the
         * loop's endAddress + $WW*2 words forward (execBRT, apu.cpp). Raw
         * 11-bit operand, no dispatch bits. */
        if (token_count >= 2) {
            int offset = parse_number(tokens[1]);
            emit_instruction(encode_instruction(0x0E, offset & 0x7FF));
        }
    }
    else if (strcmp(upper_mnemonic, "BRP") == 0) {
        /* brp - break to re-enter; currently a no-op in the emulator
         * (execBRP discards its operand), but still a real, distinct
         * mnemonic that must assemble. */
        emit_instruction(encode_instruction(0x0F, 0));
    }
    /* ADC/SBC (opcodes 0x10-0x11) share NOR/AND/ADD/SUB's toMem polarity
     * (bit8 CLEAR = write byte to dp:$offset, bit8 SET = write register Z).
     * The old code never set bit8 for the register form, so "ADC X, Y, Z"
     * silently encoded as a memory write to dp:(Z&0x7F) instead of writing
     * register Z - a real runtime correctness bug, not just a missing mode. */
    else if (strcmp(upper_mnemonic, "ADC") == 0) {
        if (token_count >= 4) {
            int rx = parse_register(tokens[1]);
            int ry = parse_register(tokens[2]);
            char first = tokens[3][0];
            if (first == '$' || first == '0' || (first >= '1' && first <= '9')) {
                int offset = parse_number(tokens[3]);
                emit_instruction(encode_instruction(0x10, ((rx & 1) << 10) | ((ry & 1) << 9) | (offset & 0xFF)));
            } else {
                int rz = parse_dest_register(tokens[3]);
                emit_instruction(encode_instruction(0x10, ((rx & 1) << 10) | ((ry & 1) << 9) | 0x100 | (rz & 0x7F)));
            }
        }
    }
    else if (strcmp(upper_mnemonic, "SBC") == 0) {
        if (token_count >= 4) {
            int rx = parse_register(tokens[1]);
            int ry = parse_register(tokens[2]);
            char first = tokens[3][0];
            if (first == '$' || first == '0' || (first >= '1' && first <= '9')) {
                int offset = parse_number(tokens[3]);
                emit_instruction(encode_instruction(0x11, ((rx & 1) << 10) | ((ry & 1) << 9) | (offset & 0xFF)));
            } else {
                int rz = parse_dest_register(tokens[3]);
                emit_instruction(encode_instruction(0x11, ((rx & 1) << 10) | ((ry & 1) << 9) | 0x100 | (rz & 0x7F)));
            }
        }
    }
    else if (strcmp(upper_mnemonic, "CME") == 0 || strcmp(upper_mnemonic, "CMN") == 0 ||
             strcmp(upper_mnemonic, "CMG") == 0 || strcmp(upper_mnemonic, "CML") == 0) {
        /* opcode 0x19, subOp = bits7-6 selects CME(00)/CMN(01)/CMG(10)/CML(11)
         * (apu.cpp's case 0x19 dispatch). subOp's LSB doubles as branch
         * direction inside each execCM*: CME/CMG always branch forward,
         * CMN/CML always branch backward - direction is not independently
         * selectable despite the doc's 4-arg "X, Y, D, $WW" syntax, so this
         * only takes X, Y, $WW (offset is 6 bits, bits5-0). */
        if (token_count >= 4) {
            int rx = parse_register(tokens[1]);
            int ry = parse_register(tokens[2]);
            /* subOp's LSB is the branch direction, so a label operand must
             * resolve to a distance whose sign matches the chosen mnemonic;
             * a plain literal offset is passed through unchanged. */
            int is_label = 0;
            int dist = resolve_relative_distance(tokens[3], &is_label);
            int forwardOnly = (strcmp(upper_mnemonic, "CME") == 0 || strcmp(upper_mnemonic, "CMG") == 0);
            int offset;
            int subop;
            if (strcmp(upper_mnemonic, "CME") == 0) subop = 0;
            else if (strcmp(upper_mnemonic, "CMN") == 0) subop = 1;
            else if (strcmp(upper_mnemonic, "CMG") == 0) subop = 2;
            else subop = 3;
            if (is_label) {
                if (forwardOnly && dist < 0) {
                    error("label is behind this CME/CMG - that direction is hardwired backward-only on real hardware for CMN/CML; use one of those instead", line_num);
                }
                if (!forwardOnly && dist > 0) {
                    error("label is ahead of this CMN/CML - that direction is hardwired forward-only on real hardware for CME/CMG; use one of those instead", line_num);
                }
                offset = dist < 0 ? -dist : dist;
                if (offset > 0x3F) {
                    error("branch target out of range (max 63 words) for CME/CMN/CMG/CML", line_num);
                }
            } else {
                offset = dist & 0x3F;
            }
            emit_instruction(encode_instruction(0x19, (uint16_t)(((rx & 1) << 10) | ((ry & 1) << 9) | (subop << 6) | (offset & 0x3F))));
        }
    }
    else if (strcmp(upper_mnemonic, "BEQ") == 0) {
        if (token_count >= 4) {
            int rx = parse_register(tokens[1]);
            int ry = parse_register(tokens[2]);
            int offset = resolve_rp_address(tokens[3]);
            uint16_t operand = ((rx & 1) << 10) | ((ry & 1) << 9) | (offset & 0xFF);
            emit_instruction(encode_instruction(0x12, operand));
        }
    }
    else if (strcmp(upper_mnemonic, "BNE") == 0) {
        if (token_count >= 4) {
            int rx = parse_register(tokens[1]);
            int ry = parse_register(tokens[2]);
            int offset = resolve_rp_address(tokens[3]);
            uint16_t operand = ((rx & 1) << 10) | ((ry & 1) << 9) | 0x100 | (offset & 0xFF);
            emit_instruction(encode_instruction(0x12, operand));
        }
    }
    else if (strcmp(upper_mnemonic, "BLT") == 0) {
        if (token_count >= 4) {
            int rx = parse_register(tokens[1]);
            int ry = parse_register(tokens[2]);
            int offset = resolve_rp_address(tokens[3]);
            uint16_t operand = ((rx & 1) << 10) | ((ry & 1) << 9) | (offset & 0xFF);
            emit_instruction(encode_instruction(0x13, operand));
        }
    }
    else if (strcmp(upper_mnemonic, "BGT") == 0) {
        if (token_count >= 4) {
            int rx = parse_register(tokens[1]);
            int ry = parse_register(tokens[2]);
            int offset = resolve_rp_address(tokens[3]);
            uint16_t operand = ((rx & 1) << 10) | ((ry & 1) << 9) | 0x100 | (offset & 0xFF);
            emit_instruction(encode_instruction(0x13, operand));
        }
    }
    else if (strcmp(upper_mnemonic, "SDB") == 0) {
        if (token_count >= 2) {
            int value = parse_number(tokens[1]);
            emit_instruction(encode_instruction(0x14, value & 0xFF));
        }
    }
    else if (strcmp(upper_mnemonic, "JMS") == 0) {
        if (token_count >= 2) {
            int addr = resolve_rp_address(tokens[1]);
            emit_instruction(encode_instruction(0x15, addr & 0xFF));
        }
    }
    else if (strcmp(upper_mnemonic, "JDP") == 0) {
        emit_instruction(encode_instruction(0x15, 0x400));
    }
    else if (strcmp(upper_mnemonic, "JSR") == 0) {
        if (token_count >= 2) {
            int addr = resolve_rp_address(tokens[1]);
            emit_instruction(encode_instruction(0x15, 0x200 | (addr & 0xFF)));
        }
    }
    else if (strcmp(upper_mnemonic, "JDPS") == 0) {
        emit_instruction(encode_instruction(0x15, 0x600));
    }
    else if (strcmp(upper_mnemonic, "STRX") == 0) {
        /* strx offsetReg, dataReg — indexed load: dataReg = mem[(dp<<8)|offsetReg]
         * opcode 0x1D, bit10=dataReg, bit9=0 (load), bit8=offsetReg */
        if (token_count >= 3) {
            int offsetReg = parse_register(tokens[1]);
            int dataReg = parse_register(tokens[2]);
            emit_instruction(encode_instruction(0x1D, ((dataReg & 1) << 10) | ((offsetReg & 1) << 8)));
        }
    }
    else if (strcmp(upper_mnemonic, "STAX") == 0) {
        /* stax dataReg, offsetReg — indexed store: mem[(dp<<8)|offsetReg] = dataReg
         * opcode 0x1D, bit10=dataReg, bit9=1 (store), bit8=offsetReg */
        if (token_count >= 3) {
            int dataReg = parse_register(tokens[1]);
            int offsetReg = parse_register(tokens[2]);
            emit_instruction(encode_instruction(0x1D, ((dataReg & 1) << 10) | 0x200 | ((offsetReg & 1) << 8)));
        }
    }
    else if (strcmp(upper_mnemonic, "JMX") == 0) {
        /* jmx — jump to (Y<<8)|X, no stack push. opcode 0x1E, bit10=0 */
        emit_instruction(encode_instruction(0x1E, 0));
    }
    else if (strcmp(upper_mnemonic, "JSX") == 0) {
        /* jsx — jump to (Y<<8)|X, pushes return address. opcode 0x1E, bit10=1 */
        emit_instruction(encode_instruction(0x1E, 0x400));
    }
    else if (strcmp(upper_mnemonic, "INC") == 0 || strcmp(upper_mnemonic, "DEC") == 0) {
        if (token_count >= 2) {
            int dec = (strcmp(upper_mnemonic, "DEC") == 0) ? 1 : 0;
            int target;
            if (strcmp(tokens[1], "X") == 0 || strcmp(tokens[1], "x") == 0) target = 0;
            else if (strcmp(tokens[1], "Y") == 0 || strcmp(tokens[1], "y") == 0) target = 1;
            else if (strcmp(tokens[1], "DP") == 0 || strcmp(tokens[1], "dp") == 0) target = 2;
            else if (strcmp(tokens[1], "SP") == 0 || strcmp(tokens[1], "sp") == 0) target = 3;
            else target = parse_number(tokens[1]) & 0x03;
            emit_instruction(encode_instruction(0x16, (uint16_t)((dec << 10) | ((target & 0x03) << 8))));
        }
    }
    else if (strcmp(upper_mnemonic, "MOV") == 0) {
        if (token_count >= 3) {
            int src = parse_register(tokens[1]);
            int dst = parse_register(tokens[2]);
            emit_instruction(encode_instruction(0x18, ((src&1)<<10) | ((dst&1)<<9)));
        }
    }
    else if (strcmp(upper_mnemonic, "EXC") == 0) {
        emit_instruction(encode_instruction(0x18, 0x100));
    }
    else if (strcmp(upper_mnemonic, "XOR") == 0) {
        if (token_count >= 4) {
            int rx  = parse_register(tokens[1]);
            int ry  = parse_register(tokens[2]);
            char first = tokens[3][0];
            if (first == '$' || first == '0' || (first >= '1' && first <= '9')) {
                int offset = parse_number(tokens[3]);
                emit_instruction(encode_instruction(0x1B, ((rx&1)<<10)|((ry&1)<<9)|0x100|(offset&0xFF)));
            } else {
                int rz = parse_register(tokens[3]);
                emit_instruction(encode_instruction(0x1B, ((rx&1)<<10)|((ry&1)<<9)|((rz&1)<<7)));
            }
        }
    }
    else if (strcmp(upper_mnemonic, "CRB") == 0) {
        if (token_count >= 4) {
            int rx  = parse_register(tokens[1]);  /* input */
            int ry  = parse_register(tokens[2]);  /* shift amount */
            char first = tokens[3][0];
            if (first == '$' || first == '0' || (first >= '1' && first <= '9')) {
                /* crb X, Y, $ZZ — store to dp:ZZ */
                int offset = parse_number(tokens[3]);
                emit_instruction(encode_instruction(0x1A, ((rx&1)<<10)|((ry&1)<<9)|0x100|(offset&0xFF)));
            } else {
                /* crb X, Y, Z — output to register */
                int rz = parse_register(tokens[3]);
                emit_instruction(encode_instruction(0x1A, ((rx&1)<<10)|((ry&1)<<9)|((rz&1)<<7)));
            }
        }
    }
    else if (strcmp(upper_mnemonic, "HLT") == 0) {
        /* Opcodes 0x1C and 0x1F are reserved (0x1D/0x1E are now STRX/STAX and
           JMX/JSX); the interpreter's default case treats any reserved
           opcode as unknown and halts. JMP 0 does NOT halt here: JMP is a
           *relative* jump and pc is already past this instruction by the
           time it executes (fetch does pc+=2 first), so offset 0 just falls
           through to the next instruction. */
        emit_instruction(encode_instruction(0x1C, 0));
    }
    else {
        char msg[MAX_LINE + 256];
        sprintf(msg, "Unknown instruction: %s", mnemonic);
        error(msg, line_num);
    }
}

/* Assemble every line of one file; .include recurses here. The directory of the
 * including file is searched, so `.include "engine.uas"` finds a sibling. */
static int include_depth = 0;

static void assemble_file(const char* path) {
    FILE* fp = fopen(path, "r");
    char line[512];
    int line_num = 0;
    const char* saved_file = current_file;
    int saved_line = current_line_num;

    if (!fp) {
        fprintf(stderr, "Cannot open input file: %s\n", path);
        exit(1);
    }
    current_file = path;
    while (fgets(line, sizeof(line), fp)) {
        size_t n = strlen(line);
        line_num++;
        if (n == sizeof(line) - 1 && line[n - 1] != '\n') {
            int c = getc(fp);
            if (c != EOF && c != '\n') error("line too long", line_num);
        }
        assemble_line(line, line_num);
    }
    fclose(fp);
    current_file = saved_file;
    current_line_num = saved_line;
}

static void assemble_include(const char* name, int line_num) {
    char clean[256], path[512];
    size_t n;
    const char* slash;

    /* strip the quotes: .include "file" */
    strncpy(clean, name, 255);
    clean[255] = '\0';
    n = strlen(clean);
    if (n >= 2 && clean[0] == '"' && clean[n - 1] == '"') {
        memmove(clean, clean + 1, n - 2);
        clean[n - 2] = '\0';
    }
    if (include_depth >= 8) error(".include nested too deeply", line_num);

    slash = strrchr(current_file, '/');
    if (slash && clean[0] != '/') {
        size_t dir = (size_t)(slash - current_file) + 1;
        if (dir > 250) dir = 250;
        memcpy(path, current_file, dir);
        strncpy(path + dir, clean, sizeof(path) - dir - 1);
        path[sizeof(path) - 1] = '\0';
    } else {
        strncpy(path, clean, sizeof(path) - 1);
        path[sizeof(path) - 1] = '\0';
    }
    include_depth++;
    assemble_file(path);
    include_depth--;
}

int main(int argc, char* argv[]) {
    const char* input_file;
    const char* output_file;
    char default_output[256];
    char* dot;
    FILE* out;
    int i;
    uint16_t inst;
    uint8_t bytes[2];

    /* Allocate instruction buffer (reduced for 16-bit DOS) */
    instructions = (uint16_t*)malloc(16384 * sizeof(uint16_t));
    if (!instructions) {
        fprintf(stderr, "Out of memory\n");
        return 1;
    }

    if (argc < 2) {
        fprintf(stderr, "Usage: %s <input.asm> [output.bin]\n", argv[0]);
        free(instructions);
        return 1;
    }

    input_file = argv[1];
    output_file = (argc >= 3) ? argv[2] : NULL;

    /* Generate output filename if not provided */
    if (!output_file) {
        strncpy(default_output, input_file, 250);
        default_output[250] = '\0';
        dot = strrchr(default_output, '.');
        if (dot) *dot = '\0';
        strcat(default_output, ".bin");
        output_file = default_output;
    }

    /* Pass 1: walk the whole file once to learn every label's address,
     * including ones defined later in the file than where they're used
     * (forward references). Encoding done during this pass is discarded -
     * find_label()/resolve_*() calls made before a label is reached will
     * fall back to treating it as a literal (usually 0), but that's fine
     * since only current_address's advancement and the label table from
     * this pass are kept. */
    assemble_file(input_file);
    flush_pending_byte();

    /* Pass 2: re-assemble from the top of the file, now that every label
     * (forward or backward) is already in the table from pass 1, so every
     * resolve_address()/resolve_relative_distance() call sees the real
     * address. Reset the address/instruction counters but keep the label
     * table - re-adding the same labels at the same addresses here is
     * harmless (assembly is deterministic, so pass 2 recomputes identical
     * addresses; find_label() returns the first match either way). Also
     * reset .ORG/.DB directive state, which pass 1 left in its end-of-file
     * condition (origin_set in particular - left set, pass 2 must rediscover
     * the first .ORG the same way pass 1 did instead of treating it as a
     * mid-file jump and padding from address 0). */
    final_pass = 1;
    current_address = 0;
    instruction_count = 0;
    origin_set = 0;
    origin_base = 0;
    db_pending = 0;
    db_pending_byte = 0;
    expect_rp = -1;

    assemble_file(input_file);
    flush_pending_byte();

    /* Write output */
    out = fopen(output_file, "wb");
    if (!out) {
        fprintf(stderr, "Cannot open output file: %s\n", output_file);
        free(instructions);
        return 1;
    }

    /* Write instructions as 16-bit big-endian */
    for (i = 0; i < instruction_count; i++) {
        inst = instructions[i];
        bytes[0] = (uint8_t)((inst >> 8) & 0xFF);
        bytes[1] = (uint8_t)(inst & 0xFF);
        fwrite(bytes, 1, 2, out);
    }

    fclose(out);

    printf("Assembled %ld instructions (%ld bytes) to %s\n",
           instruction_count, instruction_count * 2, output_file);
    printf("Labels defined: %d\n", label_count);
    {   /* APUASM_MAP=file: write every label's address ("ADDR name" a line), for profiling a program */
        const char *map = getenv("APUASM_MAP");
        if (map && map[0]) {
            FILE *mf = fopen(map, "w");
            int li;
            if (!mf) { fprintf(stderr, "apuasm: cannot write %s\n", map); return 1; }
            for (li = 0; li < label_count; li++) fprintf(mf, "%04X %s\n", (unsigned)labels[li].address, labels[li].name);
            fclose(mf);
        }
    }
    if (warning_count > 0) {
        printf("*** %d SCRATCH-REGISTER WARNING(S) ABOVE: R2-R127 results can never be read back ***\n", warning_count);
    }

    free(instructions);
    return 0;
}
