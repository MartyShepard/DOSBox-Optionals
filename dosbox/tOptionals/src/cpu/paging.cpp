/*
 *  Copyright (C) 2002-2021  The DOSBox Team
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
 */


#include <stdlib.h>
#include <assert.h>
#include <string.h>

#include "dosbox.h"
#include "mem.h"
#include "paging.h"
#include "regs.h"
#include "lazyflags.h"
#include "cpu.h"
#include "debug.h"
#include "setup.h"

#define LINK_TOTAL		(128*2024)//(64*1024)

#define USERWRITE_PROHIBITED			((cpu.cpl&cpu.mpl)==3)

// Access rights translation (from DOSBox-X, adapted)
#define ACCESS_KR   0
#define ACCESS_KRW  1
#define ACCESS_UR   2
#define ACCESS_URW  3

// bit0 = entry write, bit1 = entry user, bit2 = table write, bit3 = table user
static const Bit8u translate_array[16] = {
	ACCESS_KR,  ACCESS_KR,  ACCESS_KR,  ACCESS_KR,   // 00xx
	ACCESS_KR,  ACCESS_KRW, ACCESS_KR,  ACCESS_KRW,  // 01xx
	ACCESS_KR,  ACCESS_KR,  ACCESS_UR,  ACCESS_UR,   // 10xx
	ACCESS_KR,  ACCESS_KRW, ACCESS_UR,  ACCESS_URW   // 11xx
};

// Mapping outcome depending on access + CPL + WP
#define ACMAP_RW  0
#define ACMAP_RE  1
#define ACMAP_EE  2

static const Bit8u xlat_mapping[16] = {
	// WP=0
	ACMAP_RW, ACMAP_RW, ACMAP_RW, ACMAP_RW,   // kernel
	ACMAP_EE, ACMAP_EE, ACMAP_RE, ACMAP_RW,   // user
	// WP=1
	ACMAP_RE, ACMAP_RW, ACMAP_RE, ACMAP_RW,   // kernel
	ACMAP_EE, ACMAP_EE, ACMAP_RE, ACMAP_RW    // user
};

// Fault table: 1 = should fault
// index = access | (writing?8:0) | (user?4:0) | (wp?16:0)
static const Bit8u fault_table[32] = {
	// WP=0
	0,0,0,0,  1,1,0,0,  0,0,0,0,  1,1,1,0,
	// WP=1
	0,0,0,0,  1,1,0,0,  1,0,1,0,  1,1,1,0
};

enum PagingAccessType {
    PAGING_ACCESS_READ,
    PAGING_ACCESS_WRITE
};

enum PagingInitMode {
    PAGING_INIT_NORMAL,
    PAGING_INIT_FORCED
};

PagingBlock paging;

Bitu PageHandler::readb(PhysPt addr) {
	E_Exit("No byte handler for read from %d",addr);	
	return 0;
}
Bitu PageHandler::readw(PhysPt addr) {
	Bitu ret = (readb(addr+0) << 0);
	ret     |= (readb(addr+1) << 8);
	return ret;
}
Bitu PageHandler::readd(PhysPt addr) {
	Bitu ret = (readb(addr+0) << 0);
	ret     |= (readb(addr+1) << 8);
	ret     |= (readb(addr+2) << 16);
	ret     |= (readb(addr+3) << 24);
	return ret;
}

void PageHandler::writeb(PhysPt addr,Bitu /*val*/) {
	E_Exit("No byte handler for write to %d",addr);	
}

void PageHandler::writew(PhysPt addr,Bitu val) {
	writeb(addr+0,(Bit8u) (val >> 0));
	writeb(addr+1,(Bit8u) (val >> 8));
}
void PageHandler::writed(PhysPt addr,Bitu val) {
	writeb(addr+0,(Bit8u) (val >> 0));
	writeb(addr+1,(Bit8u) (val >> 8));
	writeb(addr+2,(Bit8u) (val >> 16));
	writeb(addr+3,(Bit8u) (val >> 24));
}

HostPt PageHandler::GetHostReadPt(Bitu /*phys_page*/) {
	return 0;
}

HostPt PageHandler::GetHostWritePt(Bitu /*phys_page*/) {
	return 0;
}

bool PageHandler::readb_checked(PhysPt addr, Bit8u * val) {
	*val=(Bit8u)readb(addr);	return false;
}
bool PageHandler::readw_checked(PhysPt addr, Bit16u * val) {
	*val=(Bit16u)readw(addr);	return false;
}
bool PageHandler::readd_checked(PhysPt addr, Bit32u * val) {
	*val=(Bit32u)readd(addr);	return false;
}
bool PageHandler::writeb_checked(PhysPt addr,Bitu val) {
	writeb(addr,val);	return false;
}
bool PageHandler::writew_checked(PhysPt addr,Bitu val) {
	writew(addr,val);	return false;
}
bool PageHandler::writed_checked(PhysPt addr,Bitu val) {
	writed(addr,val);	return false;
}

struct PF_Entry {
	Bitu cs;
	Bitu eip;
	Bitu page_addr;
	Bitu mpl;
};

#define PF_QUEUESIZE 96//120 /* Original: #define PF_QUEUESIZE 16 */

static struct {
	Bitu used;
	PF_Entry entries[PF_QUEUESIZE];
} pf_queue;

static Bits PageFaultCore(void) {
	CPU_CycleLeft += CPU_Cycles;
	CPU_Cycles     = 1;
	
  Bits ret       = CPU_Core_Full_Run();
	CPU_CycleLeft += CPU_Cycles;
  
	if (ret<0)
    E_Exit("Got a dosbox close machine in pagefault core?");
	
  if (ret)
		return ret;
  
	if (!pf_queue.used)
    E_Exit("PF Core without PF");
  
	PF_Entry * entry = &pf_queue.entries[pf_queue.used-1];
	
  X86PageEntry pentry;
	pentry.load = phys_readd(entry->page_addr);
	
  if (pentry.block.p && entry->cs == SegValue(cs) && entry->eip==reg_eip) {
		cpu.mpl = entry->mpl;
		return -1;
	}
	return 0;
}
#if defined(C_DEBUG)
  Bitu DEBUG_EnableDebugger(void);
#endif

bool first=false;

// =============================================================
// PTE WRITE WATCHPOINT
// =============================================================

#define PTE_WATCH_MAX_TARGETS 32
#define PTE_WATCH_MAX_LOGS    48

class PTEWatchPageHandler : public PageHandler {
public:

    PTEWatchPageHandler() {
        flags = 0;

        watched_page = 0;
        read_page = NULL;
        write_page = NULL;

        target_count = 0;
        log_count = 0;
    }

    void Configure(Bitu phys_page,
                   Bitu old_flags,
                   HostPt old_read,
                   HostPt old_write) {

        watched_page = phys_page;

        read_page = old_read;
        write_page = old_write;

        // Direkte TLB-Schreibzugriffe verhindern.
        // Alle Schreibzugriffe laufen über unseren Handler.
        flags = old_flags & ~PFLAG_WRITEABLE;
    }

    HostPt GetHostReadPt(Bitu phys_page) {
        if (phys_page != watched_page)
            return NULL;

        return read_page;
    }

    bool AddTarget(Bitu pte_addr) {

        if ((pte_addr >> 12) != watched_page)
            return false;

        Bitu offset = (pte_addr & 0xFFF) & ~3;

        if (offset > 0xFFC)
            return false;

        Bitu i;

        for (i = 0; i < target_count; i++) {
            if (target_offsets[i] == offset)
                return true;
        }

        if (target_count >= PTE_WATCH_MAX_TARGETS)
            return false;

        target_offsets[target_count++] = offset;

        LOG_MSG(
            "PTE-WATCH: TARGET=%08X",
            (Bitu)((watched_page << 12) + offset)
        );

        return true;
    }

    void writeb(PhysPt addr, Bitu val) {
        Store(addr, 1, val);
    }

    void writew(PhysPt addr, Bitu val) {
        Store(addr, 2, val);
    }

    void writed(PhysPt addr, Bitu val) {
        Store(addr, 4, val);
    }

private:

    void Store(PhysPt lin_addr, Bitu width, Bitu val) {

        // Die PageHandler-Adresse ist linear.
        // Hier ermitteln wir die tatsächliche physische Adresse.
        PhysPt phys_addr = PAGING_GetPhysicalAddress(lin_addr);

        Bitu old_values[PTE_WATCH_MAX_TARGETS];
        bool matched[PTE_WATCH_MAX_TARGETS];

        Bitu i;

        // Alte PTE-Werte sichern.
        for (i = 0; i < target_count; i++) {

            Bitu target_addr =
                (watched_page << 12) + target_offsets[i];

            matched[i] =
                (phys_addr < target_addr + 4) &&
                ((phys_addr + width) > target_addr);

            if (matched[i])
                old_values[i] = phys_readd(target_addr);
        }

        // Tatsächlichen Speicherzugriff ausführen.
        Bitu offset = phys_addr & 0xFFF;

        switch (width) {

        case 1:
            host_writeb(write_page + offset, (Bit8u)val);
            break;

        case 2:
            host_writew(write_page + offset, (Bit16u)val);
            break;

        case 4:
            host_writed(write_page + offset, (Bit32u)val);
            break;
        }

        // Neue PTE-Werte vergleichen.
        for (i = 0; i < target_count; i++) {

            if (!matched[i])
                continue;

            Bitu target_addr =
                (watched_page << 12) + target_offsets[i];

            Bitu new_value = phys_readd(target_addr);

          // -------------------------------------------------------------
          // Spezielle Kernel-Untersuchung unabhängig vom Log-Limit
          // -------------------------------------------------------------

          static Bitu pte_struct_dump_count = 0;
          static bool pte_watch_limit_reported = false;

          const bool special_kernel_trace =
              (cpu.cpl == 0 &&
               reg_eip == 0xC000800F &&
               pte_struct_dump_count < 4);

          // Einmal melden, wenn das normale Log-Limit erreicht wurde.
          if (log_count >= PTE_WATCH_MAX_LOGS &&
              !pte_watch_limit_reported) {

              LOG_MSG(
                  "PTE-WATCH: LOG LIMIT REACHED "
                  "EIP=%08X PTE=%08X",
                  (Bitu)reg_eip,
                  (Bitu)target_addr
              );

              pte_watch_limit_reported = true;
          }
           // Auch Schreibzugriffe protokollieren,
           // bei denen sich der Wert nicht verändert.
           // So erkennen wir auch die nachfolgende OR-Operation.
           /* if (old_values[i] == new_value)
                continue;*/

          if (log_count < PTE_WATCH_MAX_LOGS ||
              special_kernel_trace) {

            // Maschinenbytes des PTE-Schreibenden erfassen
            PhysPt code_addr = SegPhys(cs) + reg_eip;

            Bit8u op[8];
            Bitu b;

            for (b = 0; b < 8; b++)
                op[b] = mem_readb(code_addr + b);
  
                // Kernel-Aufrufkontext untersuchen
                static Bitu frame_log_count = 0;

                if (cpu.cpl == 0 &&
                    (reg_eip == 0xC0245325 ||
                     reg_eip == 0xC02454EF ||
                     reg_eip == 0xC000800F) &&
                    frame_log_count < 12) {

                    PhysPt ss_base = SegPhys(ss);
                    // Rücksprungadresse und drei mögliche Argumente
                    Bitu caller_ret = mem_readd(ss_base + reg_esp);

                    Bitu caller_arg1 = mem_readd(ss_base + reg_esp + 4);
                    Bitu caller_arg2 = mem_readd(ss_base + reg_esp + 8);
                    Bitu caller_arg3 = mem_readd(ss_base + reg_esp + 12);

                    if (reg_eip == 0xC000800F &&
                        caller_ret >= 0xC0000010 &&
                        caller_ret < 0xC1000000) {

                        Bit8u caller_code[12];
                        Bitu b;

                        for (b = 0; b < 12; b++) {
                            caller_code[b] = mem_readb(
                                SegPhys(cs) + caller_ret - 12 + b
                            );
                        }

                        LOG_MSG(
                            "PTE-WATCH-CALLER: "
                            "RET=%08X "
                            "ARG1=%08X ARG2=%08X ARG3=%08X "
                            "CODE=%02X %02X %02X %02X "
                            "%02X %02X %02X %02X "
                            "%02X %02X %02X %02X",

                            caller_ret,
                            caller_arg1,
                            caller_arg2,
                            caller_arg3,

                            caller_code[0],
                            caller_code[1],
                            caller_code[2],
                            caller_code[3],
                            caller_code[4],
                            caller_code[5],
                            caller_code[6],
                            caller_code[7],
                            caller_code[8],
                            caller_code[9],
                            caller_code[10],
                            caller_code[11]
                        );
                    }

                    // -------------------------------------------------------------
                    // Windows Kernel-Codebereich einmalig auslesen
                    // -------------------------------------------------------------

                    static bool kernel_region_dumped = false;

                    if (!kernel_region_dumped &&
                        cpu.cpl == 0 &&
                        (reg_eip == 0xC0245325 ||
                         reg_eip == 0xC02454EF)) {

                        Bitu dump_start = 0xC0007FA0;
                        Bitu dump_size  = 0x180;

                        // Bekannte Funktionssignatur bei C0007FC0 prüfen
                        Bit8u sig0 = mem_readb(SegPhys(cs) + 0xC0007FC0);
                        Bit8u sig1 = mem_readb(SegPhys(cs) + 0xC0007FC1);
                        Bit8u sig2 = mem_readb(SegPhys(cs) + 0xC0007FC2);

                        LOG_MSG(
                            "PTE-WATCH-KERNEL-REGION: "
                            "BASE=%08X SIZE=%08X "
                            "SIGNATURE=%02X %02X %02X",
                            dump_start,
                            dump_size,
                            (unsigned)sig0,
                            (unsigned)sig1,
                            (unsigned)sig2
                        );

                        Bitu dump_off;
                        Bitu dump_byte;

                        for (dump_off = 0;
                             dump_off < dump_size;
                             dump_off += 8) {

                            Bit8u code[8];

                            for (dump_byte = 0; dump_byte < 8; dump_byte++) {
                                code[dump_byte] = mem_readb(
                                    SegPhys(cs) + dump_start +
                                    dump_off + dump_byte
                                );
                            }

                            LOG_MSG(
                                "PTE-WATCH-KERNEL-CODE: "
                                "%08X "
                                "%02X %02X %02X %02X "
                                "%02X %02X %02X %02X",

                                (Bitu)(dump_start + dump_off),

                                (unsigned)code[0],
                                (unsigned)code[1],
                                (unsigned)code[2],
                                (unsigned)code[3],
                                (unsigned)code[4],
                                (unsigned)code[5],
                                (unsigned)code[6],
                                (unsigned)code[7]
                            );
                        }

                        kernel_region_dumped = true;
                    }
                    
                    PhysPt frame_addr = ss_base + reg_ebp;

                    Bitu saved_ebp = 0;
                    Bitu return_addr = 0;

                    // Nur einen plausiblen EBP-Stackframe untersuchen.
                    if (reg_ebp >= reg_esp &&
                        (reg_ebp - reg_esp) < 0x10000) {

                        saved_ebp = mem_readd(frame_addr);
                        return_addr = mem_readd(frame_addr + 4);
                    }

                    // Zusätzliche Stackwerte für die Aufrufanalyse
                    Bitu esp0 = mem_readd(ss_base + reg_esp + 0x00);
                    Bitu esp4 = mem_readd(ss_base + reg_esp + 0x04);
                    Bitu esp8 = mem_readd(ss_base + reg_esp + 0x08);
                    Bitu espC = mem_readd(ss_base + reg_esp + 0x0C);

                    Bitu ebp8  = mem_readd(frame_addr + 0x08);
                    Bitu ebpC  = mem_readd(frame_addr + 0x0C);
                    Bitu ebp10 = mem_readd(frame_addr + 0x10);
                    Bitu ebp14 = mem_readd(frame_addr + 0x14);

                    LOG_MSG(
                        "PTE-WATCH-STACK: "
                        "EIP=%08X "
                        "ESP+00=%08X ESP+04=%08X "
                        "ESP+08=%08X ESP+0C=%08X "
                        "EBP+08=%08X EBP+0C=%08X "
                        "EBP+10=%08X EBP+14=%08X",
                        (Bitu)reg_eip,
                        esp0, esp4, esp8, espC,
                        ebp8, ebpC, ebp10, ebp14
                    );
                
                    LOG_MSG(
                        "PTE-WATCH-FRAME: "
                        "CS:EIP=%04X:%08X "
                        "SS=%04X SSBASE=%08X "
                        "ESP=%08X EBP=%08X "
                        "SAVED_EBP=%08X RETURN=%08X",

                        (Bitu)SegValue(cs),
                        (Bitu)reg_eip,
                        (Bitu)SegValue(ss),
                        (Bitu)ss_base,
                        (Bitu)reg_esp,
                        (Bitu)reg_ebp,
                        (Bitu)saved_ebp,
                        (Bitu)return_addr
                    );

                    frame_log_count++;
                }

                PhysPt edi_phys = 0;

                if (cpu.cpl == 0 &&
                    (reg_eip == 0xC000800F ||
                     reg_eip == 0xC0008012)) {

                    edi_phys = PAGING_GetPhysicalAddress(reg_edi);
                }

                // Windows PTE-Verwaltungsstrukturen untersuchen
                static Bitu pte_struct_dump_count = 0;

                if (cpu.cpl == 0 &&
                  reg_eip == 0xC000800F &&
                  pte_struct_dump_count < 4) {

                    Bitu old_pt_base = mem_readd(reg_eax - 0x10);
                    Bitu new_pt_base = mem_readd(reg_ebx - 0x10);

                    Bit8u old_flags = mem_readb(reg_eax + 0x24);
                    Bit8u new_flags = mem_readb(reg_ebx + 0x24);

                    Bitu old_aux = mem_readd(reg_eax + 0x30);
                    Bitu new_aux = mem_readd(reg_ebx + 0x30);

                    Bitu rec00 = mem_readd(reg_edx + 0x00);
                    Bitu rec04 = mem_readd(reg_edx + 0x04);
                    Bitu rec08 = mem_readd(reg_edx + 0x08);
                    Bitu rec0C = mem_readd(reg_edx + 0x0C);
                    Bitu rec10 = mem_readd(reg_edx + 0x10);
                    Bitu rec14 = mem_readd(reg_edx + 0x14);

                  // -------------------------------------------------------------
                  // Tatsächliche Callback-Parameter berechnen
                  // -------------------------------------------------------------

                  Bitu callback_page_offset =
                      (rec14 << 12) + mem_readd(reg_ebx + 0x04);

                  Bitu callback_aux_offset = rec04;

                  Bitu callback1_src =
                      callback_page_offset;

                  Bitu callback1_dst =
                      old_aux + callback_aux_offset;

                  Bitu callback2_src =
                      new_aux + callback_aux_offset;

                  Bitu callback2_dst =
                      callback_page_offset;

                  // Segmentbasen der String-Operationen
                  Bitu ds_base = SegPhys(ds);
                  Bitu es_base = SegPhys(es);

                  // Tatsächliche lineare Adressen
                  Bitu callback1_src_lin = ds_base + callback1_src;
                  Bitu callback1_dst_lin = es_base + callback1_dst;

                  Bitu callback2_src_lin = ds_base + callback2_src;
                  Bitu callback2_dst_lin = es_base + callback2_dst;

                  // CH enthält das ursprüngliche PTE-Byte.
                  // Bit 6 steuert den ersten Callback.
                  Bitu pte_byte = (reg_ecx >> 8) & 0xff;

                  Bitu callback1_active =
                      (pte_byte & 0x40) ? 1 : 0;

                  Bitu direction_flag =
                      (reg_flags & 0x400) ? 1 : 0;

                  LOG_MSG(
                      "PTE-WATCH-COPYARGS: "
                      "CH=%02X CB1_ACTIVE=%u DF=%u "
                      "DS=%04X DSBASE=%08X "
                      "ES=%04X ESBASE=%08X "
                      "PAGE=%08X AUX_OFF=%08X "
                      "CB1_SRC=%08X CB1_DST=%08X "
                      "CB2_SRC=%08X CB2_DST=%08X",

                      (unsigned)pte_byte,
                      (unsigned)callback1_active,
                      (unsigned)direction_flag,

                      (unsigned)SegValue(ds),
                      (Bitu)ds_base,
                      (unsigned)SegValue(es),
                      (Bitu)es_base,

                      (Bitu)callback_page_offset,
                      (Bitu)callback_aux_offset,

                      (Bitu)callback1_src_lin,
                      (Bitu)callback1_dst_lin,
                      (Bitu)callback2_src_lin,
                      (Bitu)callback2_dst_lin
);
                    LOG_MSG(
                        "PTE-WATCH-STRUCT: "
                        "OLD_PT=%08X NEW_PT=%08X "
                        "OLD_FLAGS=%02X NEW_FLAGS=%02X "
                        "OLD_AUX=%08X NEW_AUX=%08X "
                        "REC00=%08X REC04=%08X "
                        "CALL08=%08X CALL0C=%08X "
                        "REC10=%08X REC14=%08X",

                        old_pt_base,
                        new_pt_base,
                        (unsigned)old_flags,
                        (unsigned)new_flags,
                        old_aux,
                        new_aux,
                        rec00,
                        rec04,
                        rec08,
                        rec0C,
                        rec10,
                        rec14
                    );
                    // -------------------------------------------------------------
                    // Windows Callback-Funktionen einmalig auslesen
                    // -------------------------------------------------------------

                    static Bitu callback_dumped[8];
                    static Bitu callback_dumped_count = 0;

                    Bitu callback_targets[2];

                    callback_targets[0] = rec08;
                    callback_targets[1] = rec0C;

                    Bitu cb_index;
                    Bitu offset;
                    Bitu k;
                    Bitu j;

                    for (cb_index = 0; cb_index < 2; cb_index++) {

                        Bitu callback = callback_targets[cb_index];
                        bool already_dumped = false;

                        if (callback == 0 ||
                            callback < 0xC0000000 ||
                            callback >= 0xC2000000) {

                            LOG_MSG(
                                "PTE-WATCH-CALLBACK: "
                                "SLOT=%u TARGET=%08X SKIPPED",
                                (unsigned)cb_index,
                                callback
                            );

                            continue;
                        }

                        // Bereits erfasste Callback-Funktion überspringen.
                        for (j = 0; j < callback_dumped_count; j++) {

                            if (callback_dumped[j] == callback) {
                                already_dumped = true;
                                break;
                            }
                        }

                        if (already_dumped)
                            continue;

                        if (callback_dumped_count >= 8)
                            continue;

                        callback_dumped[callback_dumped_count++] = callback;

                        LOG_MSG(
                            "PTE-WATCH-CALLBACK: "
                            "SLOT=%u TARGET=%08X",
                            (unsigned)cb_index,
                            callback
                        );

                        // Erste 64 Bytes der Callback-Funktion lesen.
                        for (offset = 0; offset < 0x100; offset += 8) {

                            Bit8u code[8];

                            for (k = 0; k < 8; k++) {
                                code[k] = mem_readb(callback + offset + k);
                            }

                            LOG_MSG(
                                "PTE-WATCH-CALLBACK-CODE: "
                                "%08X "
                                "%02X %02X %02X %02X "
                                "%02X %02X %02X %02X",

                                (Bitu)(callback + offset),

                                (unsigned)code[0],
                                (unsigned)code[1],
                                (unsigned)code[2],
                                (unsigned)code[3],
                                (unsigned)code[4],
                                (unsigned)code[5],
                                (unsigned)code[6],
                                (unsigned)code[7]
                            );
                        }
                    }
                    pte_struct_dump_count++;
                }

                LOG_MSG(
                    "PTE-WATCH: PTE=%08X "
                    "%08X -> %08X "
                    "STORE=%u PHYS=%08X LIN=%08X "
                    "VALUE=%08X "
                    "CS:EIP=%04X:%08X "
                    "CPL=%u MPL=%u "
                    "CR0=%08X"
                    " CSBASE=%08X "
                    "CODE=%02X %02X %02X %02X "
                    "%02X %02X %02X %02X "
                    " GPR: EAX=%08X EBX=%08X "
                    "ECX=%08X EDX=%08X "
                    "ESI=%08X EDI=%08X "
                    "EBP=%08X ESP=%08X "
                    "FLAGS=%08X CHANGED=%u"
                    " EDI_PHYS=%08X",

                    (Bitu)target_addr,
                    (Bitu)old_values[i],
                    (Bitu)new_value,

                    (unsigned)width,
                    (Bitu)phys_addr,
                    (Bitu)lin_addr,
                    (Bitu)val,

                    (Bitu)SegValue(cs),
                    (Bitu)reg_eip,

                    (unsigned)cpu.cpl,
                    (unsigned)cpu.mpl,

                    (Bitu)cpu.cr0,
                    
                    (Bitu)SegPhys(cs),

                    (unsigned)op[0],
                    (unsigned)op[1],
                    (unsigned)op[2],
                    (unsigned)op[3],
                    (unsigned)op[4],
                    (unsigned)op[5],
                    (unsigned)op[6],
                    (unsigned)op[7],
                    (Bitu)reg_eax,
                    (Bitu)reg_ebx,
                    (Bitu)reg_ecx,
                    (Bitu)reg_edx,
                    (Bitu)reg_esi,
                    (Bitu)reg_edi,
                    (Bitu)reg_ebp,
                    (Bitu)reg_esp,
                    (Bitu)reg_flags,
                    (unsigned)(old_values[i] != new_value),
                    (Bitu)edi_phys
                );

                log_count++;
            }
        }
    }

    Bitu watched_page;

    HostPt read_page;
    HostPt write_page;

    Bitu target_offsets[PTE_WATCH_MAX_TARGETS];
    Bitu target_count;
    Bitu log_count;
};

static PTEWatchPageHandler pte_watch_handler;

static bool pte_watch_installed = false;
static Bitu pte_watch_phys_page = 0xFFFFFFFF;

static bool PTEWatch_Arm(Bitu pte_addr) {

    Bitu phys_page = pte_addr >> 12;

    // Bereits installiert?
    if (pte_watch_installed) {

        if (phys_page != pte_watch_phys_page) {

            LOG_MSG(
                "PTE-WATCH: DIFFERENT PT PAGE "
                "OLD=%08X NEW=%08X",
                (Bitu)(pte_watch_phys_page << 12),
                (Bitu)(phys_page << 12)
            );

            return false;
        }

        return pte_watch_handler.AddTarget(pte_addr);
    }

    // Liegt die physische Seite innerhalb des RAM?
    if (phys_page >= MEM_TotalPages()) {
        LOG_MSG("PTE-WATCH: INVALID RAM PAGE %08X",
                (Bitu)phys_page);
        return false;
    }

    PageHandler *old_handler = MEM_GetPageHandler(phys_page);

    if (!old_handler ||
        !(old_handler->flags & PFLAG_WRITEABLE)) {

        LOG_MSG("PTE-WATCH: PAGE NOT WRITEABLE %08X",
                (Bitu)phys_page);

        return false;
    }

    HostPt old_read =
        old_handler->GetHostReadPt(phys_page);

    HostPt old_write =
        old_handler->GetHostWritePt(phys_page);

    if (!old_read || !old_write) {
        LOG_MSG("PTE-WATCH: NO HOST POINTER");
        return false;
    }

    pte_watch_handler.Configure(
        phys_page,
        old_handler->flags,
        old_read,
        old_write
    );

    if (!pte_watch_handler.AddTarget(pte_addr))
        return false;

    MEM_SetPageHandler(
        phys_page,
        1,
        &pte_watch_handler
    );

    pte_watch_phys_page = phys_page;
    pte_watch_installed = true;

    // Wichtig: Alte TLB-Zuordnungen verwerfen.
    PAGING_ClearTLB();

    LOG_MSG(
        "PTE-WATCH: INSTALLED PHYS_PAGE=%08X",
        (Bitu)(phys_page << 12)
    );

    return true;
}

static INLINE bool PagingIsUserAccess(void){
    return ((cpu.cpl & cpu.mpl) == 3);
}

static INLINE bool PagingWriteProtectEnabled(void){
    return ((cpu.cr0 & 0x10000) != 0);
}

void PAGING_PageFault(PhysPt lin_addr,Bitu page_addr,Bitu faultcode) {
	LazyFlags old_lflags;
  
	memcpy(&old_lflags, &lflags, sizeof(LazyFlags));
  
	PF_Entry   * entry= &pf_queue.entries[pf_queue.used++];  
	CPU_Decoder* old_cpudecoder;
  
	old_cpudecoder  = cpudecoder;
	cpudecoder      = &PageFaultCore;
	paging.cr2      = lin_addr;

	entry->cs       = SegValue(cs);
	entry->eip      = reg_eip;
	entry->page_addr= page_addr;
	entry->mpl      = cpu.mpl;
  
  // PTE-Watchpoint für Windows-User-Schreibschutzseiten
  const bool trace_protection =
      ((faultcode & 0x07) == 0x07);

  // Die drei zuvor identifizierten Adressbereiche
  const bool trace_low_region =
      (lin_addr < 0x00110000);

  Bitu current_pte = phys_readd(page_addr);

  // Present=1, RW=0, US=1
  const bool user_readonly_pte =
      ((current_pte & 0x07) == 0x05);

  if (trace_protection &&
      trace_low_region &&
      user_readonly_pte) {

      PTEWatch_Arm(page_addr);
  }

    // Nur die ersten 12 User-Schreibschutzfehler untersuchen
  static Bitu pf_code_trace_count = 0;

  if (((faultcode & 0x07) == 0x07) &&
      (lin_addr < 0x00100000) &&
      (pf_code_trace_count < 12)) {

      // Lineare Adresse der aktuellen CS:EIP-Instruktion
      PhysPt code_addr = SegPhys(cs) + reg_eip;

      // Maschinenbytes der fehlerauslösenden Instruktion
      Bit8u op0 = mem_readb(code_addr + 0);
      Bit8u op1 = mem_readb(code_addr + 1);
      Bit8u op2 = mem_readb(code_addr + 2);
      Bit8u op3 = mem_readb(code_addr + 3);
      Bit8u op4 = mem_readb(code_addr + 4);
      Bit8u op5 = mem_readb(code_addr + 5);
      Bit8u op6 = mem_readb(code_addr + 6);
      Bit8u op7 = mem_readb(code_addr + 7);

      LOG_MSG(
          "PFTRACE-CODE: LIN=%08X CS:EIP=%04X:%08X "
          "BYTES=%02X %02X %02X %02X %02X %02X %02X %02X "
          "EAX=%08X EBX=%08X ECX=%08X EDX=%08X "
          "ESI=%08X EDI=%08X EBP=%08X ESP=%08X"
          " VM=%u FLAGS=%08X "
          "CSBASE=%08X "
          "DS=%04X DSBASE=%08X "
          "ES=%04X ESBASE=%08X "
          "SS=%04X SSBASE=%08X",

          (Bitu)lin_addr,
          (Bitu)SegValue(cs),
          (Bitu)reg_eip,

          (unsigned)op0,
          (unsigned)op1,
          (unsigned)op2,
          (unsigned)op3,
          (unsigned)op4,
          (unsigned)op5,
          (unsigned)op6,
          (unsigned)op7,

          (Bitu)reg_eax,
          (Bitu)reg_ebx,
          (Bitu)reg_ecx,
          (Bitu)reg_edx,
          (Bitu)reg_esi,
          (Bitu)reg_edi,
          (Bitu)reg_ebp,
          (Bitu)reg_esp,
          
          (unsigned)((reg_flags & FLAG_VM) != 0),
          (Bitu)reg_flags,

          (Bitu)SegPhys(cs),

          (Bitu)SegValue(ds),
          (Bitu)SegPhys(ds),

          (Bitu)SegValue(es),
          (Bitu)SegPhys(es),

          (Bitu)SegValue(ss),
          (Bitu)SegPhys(ss)          
      );

      pf_code_trace_count++;
  }

  // -------------------------------------------------------------
  // DOSMGR Page-Fault Diagnose
  // -------------------------------------------------------------

  if (cpu.cpl == 0 &&
      (reg_eip == 0xC0245325 ||
       reg_eip == 0xC024538D)) {

      Bit8u code[16];

      Bitu pf_i;

      PhysPt code_addr = SegPhys(cs) + reg_eip;

      for (pf_i = 0; pf_i < 16; pf_i++)
          code[pf_i] = mem_readb(code_addr + pf_i);

      PhysPt stack_addr = SegPhys(ss) + reg_esp;

      // -------------------------------------------------------------
      // Tatsächliche x86-Effektivadressen
      // -------------------------------------------------------------

      Bitu ea_offset = 0;

      if (reg_eip == 0xC024538D) {
          // BTS DWORD PTR [ECX+EAX*4], 0
          ea_offset = reg_ecx + (reg_eax << 2);
      }
      else if (reg_eip == 0xC0245325) {
          // AND DWORD PTR [EDI+ESI*4], EDX
          ea_offset = reg_edi + (reg_esi << 2);
      }

      Bitu ds_base = SegPhys(ds);
      Bitu ea_linear = ds_base + ea_offset;

      LOG_MSG(
          "DOSMGR-PF-EA: "
          "DS=%04X DSBASE=%08X "
          "EA_OFFSET=%08X "
          "EA_LINEAR=%08X "
          "PF_LINEAR=%08X "
          "DIFF=%08X",

          (Bitu)SegValue(ds),
          (Bitu)ds_base,
          (Bitu)ea_offset,
          (Bitu)ea_linear,
          (Bitu)lin_addr,
          (Bitu)(lin_addr - ea_linear)
      );

      LOG_MSG(
          "DOSMGR-PF: "
          "LIN=%08X ERROR=%02X "
          "CS:EIP=%04X:%08X "
          "CR0=%08X CR3=%08X "
          "PDE_ADDR=%08X PDE=%08X",

          (Bitu)lin_addr,
          (Bitu)faultcode,
          (Bitu)SegValue(cs),
          (Bitu)reg_eip,
          (Bitu)cpu.cr0,
          (Bitu)paging.cr3,
          (Bitu)page_addr,
          (Bitu)phys_readd(page_addr)
      );

      LOG_MSG(
          "DOSMGR-PF-CODE: "
          "%08X "
          "%02X %02X %02X %02X "
          "%02X %02X %02X %02X "
          "%02X %02X %02X %02X "
          "%02X %02X %02X %02X",

          (Bitu)reg_eip,
          code[0], code[1], code[2], code[3],
          code[4], code[5], code[6], code[7],
          code[8], code[9], code[10], code[11],
          code[12], code[13], code[14], code[15]
      );

      LOG_MSG(
          "DOSMGR-PF-REGS: "
          "EAX=%08X EBX=%08X ECX=%08X EDX=%08X "
          "ESI=%08X EDI=%08X EBP=%08X ESP=%08X "
          "FLAGS=%08X",

          (Bitu)reg_eax,
          (Bitu)reg_ebx,
          (Bitu)reg_ecx,
          (Bitu)reg_edx,
          (Bitu)reg_esi,
          (Bitu)reg_edi,
          (Bitu)reg_ebp,
          (Bitu)reg_esp,
          (Bitu)reg_flags
      );

      LOG_MSG(
          "DOSMGR-PF-STACK: "
          "%08X %08X %08X %08X "
          "%08X %08X %08X %08X",

          (Bitu)mem_readd(stack_addr + 0),
          (Bitu)mem_readd(stack_addr + 4),
          (Bitu)mem_readd(stack_addr + 8),
          (Bitu)mem_readd(stack_addr + 12),
          (Bitu)mem_readd(stack_addr + 16),
          (Bitu)mem_readd(stack_addr + 20),
          (Bitu)mem_readd(stack_addr + 24),
          (Bitu)mem_readd(stack_addr + 28)
      );
  }

  Bitu entry_before = phys_readd(page_addr);
  
  LOG_MSG(
      "PFTRACE-BEFORE: LIN=%08X ENTRY_ADDR=%08X ENTRY=%08X "
      "ERROR=%02X CS:EIP=%04X:%08X "
      "CR0=%08X CR3=%08X CPL=%u MPL=%u",
      (Bitu)lin_addr,
      (Bitu)page_addr,
      (Bitu)entry_before,
      (Bitu)faultcode,
      (Bitu)SegValue(cs),
      (Bitu)reg_eip,
      (Bitu)cpu.cr0,
      (Bitu)paging.cr3,
      (Bitu)cpu.cpl,
      (Bitu)cpu.mpl
  );
  
	cpu.mpl         = 3;

	CPU_Exception(EXCEPTION_PF,faultcode);

	DOSBOX_RunMachine();
  // VGA Page Fault: Zustand nach der Gastbehandlung kontrollieren
  const bool trace_vga =
      (lin_addr >= 0xB8000 && lin_addr < 0xC0000);

  const bool trace_low_user_write_pf =
      ((faultcode & 0x07) == 0x07) &&
      (lin_addr < 0x00100000);

  // Windows 95: problematische Speicherregion
  const bool trace_windows_region =
      (lin_addr >= 0xE1C00000 &&
       lin_addr <  0xE2100000);

  if (trace_vga ||
      trace_low_user_write_pf ||
      trace_windows_region) {
      Bitu entry_after = phys_readd(page_addr);

      LOG_MSG(
          "PFTRACE-RETURN: LIN=%08X "
          "ENTRY_ADDR=%08X ENTRY=%08X -> %08X "
          "P=%u RW=%u US=%u "
          "ERROR=%02X CS:EIP=%04X:%08X",

          (Bitu)lin_addr,
          (Bitu)page_addr,
          (Bitu)entry_before,
          (Bitu)entry_after,

          (unsigned)((entry_after & 0x01) != 0),
          (unsigned)((entry_after & 0x02) != 0),
          (unsigned)((entry_after & 0x04) != 0),

          (Bitu)faultcode,
          (Bitu)entry->cs,
          (Bitu)entry->eip
      );
  }  
	pf_queue.used--;
  
	memcpy(&lflags, &old_lflags, sizeof(LazyFlags));
	cpudecoder=old_cpudecoder;
}

static INLINE void InitPageUpdateLink(Bitu relink,PhysPt addr) {
	if (relink == 0)
    return;
  
	if (paging.links.used) {
		if (paging.links.entries[paging.links.used-1] == (addr>>12)) {
			paging.links.used--;
			PAGING_UnlinkPages(addr>>12,1);
		}
	}
	if (relink>1)
    PAGING_LinkPage_ReadOnly(addr>>12,relink);
}

static INLINE void InitPageCheckPresence(PhysPt lin_addr,bool writing,X86PageEntry& table,X86PageEntry& entry) {
	Bitu lin_page   = lin_addr >> 12;
	Bitu d_index    = lin_page >> 10;
	Bitu t_index    = lin_page & 0x3ff;
  
	Bitu table_addr = (paging.base.page<<12)+d_index*4;
	table.load      = phys_readd(table_addr);
	
  if (!table.block.p) {
	//LOG(LOG_PAGING,LOG_NORMAL)("NP Table");
		
    PAGING_PageFault(lin_addr,table_addr, (writing?0x02:0x00) | (((cpu.cpl&cpu.mpl)==0)?0x00:0x04));
		table.load    = phys_readd(table_addr);
		
    if (GCC_UNLIKELY(!table.block.p))
			E_Exit("Pagefault didn't correct table");
	}
	Bitu entry_addr = (table.block.base<<12)+t_index*4;
	entry.load      = phys_readd(entry_addr);
  
	if (!entry.block.p) {
  //LOG(LOG_PAGING,LOG_NORMAL)("NP Page");
    PAGING_PageFault(lin_addr,entry_addr,(writing?0x02:0x00) | (((cpu.cpl&cpu.mpl)==0)?0x00:0x04));
		entry.load    = phys_readd(entry_addr);
		
    if (GCC_UNLIKELY(!entry.block.p))
			E_Exit("Pagefault didn't correct page");
	}
}
	
static INLINE bool InitPageCheckPresence_CheckOnly(PhysPt lin_addr,bool writing,X86PageEntry& table,X86PageEntry& entry) {
	Bitu lin_page   = lin_addr >> 12;
	Bitu d_index    = lin_page >> 10;
	Bitu t_index    = lin_page & 0x3ff;
  
	Bitu table_addr = (paging.base.page<<12)+d_index*4;
	table.load      = phys_readd((PhysPt)table_addr);//phys_readd(table_addr);
	
  if (!table.block.p) {
		paging.cr2          = lin_addr;
		cpu.exception.which = EXCEPTION_PF;
		cpu.exception.error =(writing?0x02:0x00) | (((cpu.cpl&cpu.mpl)==0)?0x00:0x04);
		return false;
	}
  
	Bitu entry_addr = (table.block.base<<12)+t_index*4;
	entry.load      = phys_readd(entry_addr);
	
  if (!entry.block.p) {
		paging.cr2          = lin_addr;
		cpu.exception.which = EXCEPTION_PF;
		cpu.exception.error = (writing?0x02:0x00) | (((cpu.cpl&cpu.mpl)==0)?0x00:0x04);
		return false;
	}
  
	return true;
}

// check if a user-level memory access would trigger a privilege page fault
static INLINE bool InitPage_CheckUseraccess(Bitu u1,Bitu u2) {
	switch (CPU_ArchitectureType) {
	case CPU_ARCHTYPE_MIXED:
	case CPU_ARCHTYPE_386SLOW:
	case CPU_ARCHTYPE_386FAST:
	default:
		return ((u1)==0) && ((u2)==0);
	case CPU_ARCHTYPE_486OLDSLOW:
	case CPU_ARCHTYPE_486NEWSLOW:
	case CPU_ARCHTYPE_PENTIUMSLOW:
	case CPU_ARCHTYPE_PPROSLOW:
	case CPU_ARCHTYPE_PMMXSLOW:
		return ((u1)==0) || ((u2)==0);
	}
}

class InitPageHandler : public PageHandler {
public:
	InitPageHandler() {
		flags = PFLAG_INIT | PFLAG_NOCODE;
	}
  
	// =====================================================
	// Zugriffsmethoden – prüfen jetzt den Rückgabewert
	// =====================================================
	Bitu readb(PhysPt addr) {
		Bitu needs_reset = 0;
		if (InitPage(addr, false, needs_reset)) {
			Bit8u val = mem_readb(addr);
			InitPageUpdateLink(needs_reset, addr);
			return val;
		}
		return 0;		// Zugriff verboten
	}

	Bitu readw(PhysPt addr) {
		Bitu needs_reset = 0;
		if (InitPage(addr, false, needs_reset)) {
			Bit16u val = mem_readw(addr);
			InitPageUpdateLink(needs_reset, addr);
			return val;
		}
		return 0;
	}

	Bitu readd(PhysPt addr) {
		Bitu needs_reset = 0;
		if (InitPage(addr, false, needs_reset)) {
			Bit32u val = mem_readd(addr);
			InitPageUpdateLink(needs_reset, addr);
			return val;
		}
		return 0;
	}

	void writeb(PhysPt addr, Bitu val) {
		Bitu needs_reset = 0;
		if (InitPage(addr, true, needs_reset)) {
			mem_writeb(addr, val);
			InitPageUpdateLink(needs_reset, addr);
		}
	}

	void writew(PhysPt addr, Bitu val) {
		Bitu needs_reset = 0;
		if (InitPage(addr, true, needs_reset)) {
			mem_writew(addr, val);
			InitPageUpdateLink(needs_reset, addr);
		}
	}

	void writed(PhysPt addr, Bitu val) {
		Bitu needs_reset = 0;
		if (InitPage(addr, true, needs_reset)) {
			mem_writed(addr, val);
			InitPageUpdateLink(needs_reset, addr);
		}
	}
  
	bool readb_checked(PhysPt addr, Bit8u * val) {
		if (InitPageCheckOnly(addr,false)) {
			*val=mem_readb(addr);
			return false;
		}
		return true;
	}
	bool readw_checked(PhysPt addr, Bit16u * val) {
		if (InitPageCheckOnly(addr,false)){
			*val=mem_readw(addr);
			return false;
		}
		return true;
	}
	bool readd_checked(PhysPt addr, Bit32u * val) {
		if (InitPageCheckOnly(addr,false)) {
			*val=mem_readd(addr);
			return false;
		}
		return true;
	}
	bool writeb_checked(PhysPt addr,Bitu val) {
		if (InitPageCheckOnly(addr,true)) {
			mem_writeb(addr,val);
			return false;
		}
		return true;
	}
	bool writew_checked(PhysPt addr,Bitu val) {
		if (InitPageCheckOnly(addr,true)) {
			mem_writew(addr,val);
			return false;
		}
		return true;
	}
	bool writed_checked(PhysPt addr,Bitu val) {
		if (InitPageCheckOnly(addr,true)) {
			mem_writed(addr,val);
			return false;
		}
		return true;
	}
  
	// =====================================================
	// InitPage – jetzt mit bool-Rückgabe
	// true  = Zugriff erlaubt
	// false = Zugriff verboten (kein Speicherzugriff ausführen)
	// =====================================================
	bool InitPage(Bitu lin_addr, bool writing, Bitu & needs_reset) {
		needs_reset = 0;
		Bitu lin_page = lin_addr >> 12;
		Bitu phys_page;

		if (!paging.enabled) {
			if (lin_page < LINK_START)
				phys_page = paging.firstmb[lin_page];
			else
				phys_page = lin_page;
			PAGING_LinkPage(lin_page, phys_page);
			return true;
		}

		X86PageEntry table;
		X86PageEntry entry;
		InitPageCheckPresence(lin_addr, writing, table, entry);

		bool isUser = ((cpu.cpl & cpu.mpl) == 3);
		bool wp     = (cpu.cr0 & 0x10000) != 0;

		Bit8u access = translate_array[
			(table.block.us << 3) | (table.block.wr << 2) |
			(entry.block.us << 1) |  entry.block.wr
		];

		Bit8u ft_index = access | (writing ? 8 : 0) | (isUser ? 4 : 0) | (wp ? 16 : 0);

		if (GCC_UNLIKELY(fault_table[ft_index])) {
			Bit8u faultcode = 0x01 |
			                  (writing ? 0x02 : 0x00) |
			                  (isUser  ? 0x04 : 0x00);
      
			PAGING_PageFault(lin_addr,
				(table.block.base << 12) + ((lin_page & 0x3ff) * 4),
				faultcode);

			// Nach dem Fault neu laden
			InitPageCheckPresence(lin_addr, writing, table, entry);


      // CPU-Zustand nach dem Fault erneut bestimmen
      isUser = ((cpu.cpl & cpu.mpl) == 3);
      wp     = (cpu.cr0 & 0x10000) != 0;
      
			access = translate_array[
				(table.block.us << 3) | (table.block.wr << 2) |
				(entry.block.us << 1) |  entry.block.wr
			];

			ft_index = access | (writing ? 8 : 0) | (isUser  ? 4 : 0) | (wp  ? 16 : 0);

			// Immer noch verboten?
			if (fault_table[ft_index]) {
				// Kein Mapping anlegen und Zugriff verweigern
				PAGING_UnlinkPages(lin_page, 1);
				return false;
			}
		}

		// Accessed / Dirty Bits setzen
		if (!table.block.a) {
			table.block.a = 1;
			phys_writed((paging.base.page << 12) + ((lin_page >> 10) * 4), table.load);
		}
		if (!entry.block.a || (writing && !entry.block.d)) {
			entry.block.a = 1;
			if (writing) entry.block.d = 1;
			phys_writed((table.block.base << 12) + ((lin_page & 0x3ff) * 4), entry.load);
		}

		phys_page = entry.block.base;

		// Mapping-Entscheidung
		Bit8u map_index = access | (isUser ? 4 : 0) | (wp ? 8 : 0);

    // --- Gezielte Diagnose für MS-DOS-Fenster (B8000) ---
    if (lin_addr >= 0xB8000 && lin_addr < 0xC0000) {
        LOG_MSG(
            "B8000-INIT: LIN=%08X writing=%u "
            "isUser=%u wp=%u access=%u map=%u "
            "phys=%08X result=%s "
            "CS:EIP=%04X:%08X CPL=%u MPL=%u",
            (Bitu)lin_addr,
            (unsigned)writing,
            (unsigned)isUser,
            (unsigned)wp,
            (unsigned)access,
            (unsigned)xlat_mapping[map_index & 0x0F],
            (Bitu)(phys_page << 12),
            (xlat_mapping[map_index & 0x0F] == ACMAP_EE) ? "DENIED" :
            (xlat_mapping[map_index & 0x0F] == ACMAP_RE) ? "RO" : "RW",
            (Bitu)SegValue(cs),
            (Bitu)reg_eip,
            (unsigned)cpu.cpl,
            (unsigned)cpu.mpl
        );
    }
    
		switch (xlat_mapping[map_index & 0x0F]) {   
		case ACMAP_RW:
			PAGING_LinkPage(lin_page, phys_page);
			break;

		case ACMAP_RE:
			PAGING_LinkPage_ReadOnly(lin_page, phys_page);
			break;

		case ACMAP_EE:
			// Kein Mapping + Zugriff verweigern
			PAGING_UnlinkPages(lin_page, 1);
			return false;

		default:
			PAGING_LinkPage_ReadOnly(lin_page, phys_page);
			break;
		}

		return true;		// Zugriff erlaubt
	}
	// -------------------------------------------------
	// InitPageCheckOnly
	// -------------------------------------------------  
	bool InitPageCheckOnly(Bitu lin_addr,bool writing) {
		Bitu lin_page=lin_addr >> 12;

		if (!paging.enabled) {
			Bitu phys_page = (lin_page < LINK_START) ? paging.firstmb[lin_page] : lin_page;
			PAGING_LinkPage(lin_page, phys_page);
			return true;
		}

		X86PageEntry table;
		X86PageEntry entry;

		if (!InitPageCheckPresence_CheckOnly(lin_addr, writing, table, entry))
			return false;

		const bool isUser = ((cpu.cpl & cpu.mpl) == 3);
		const bool wp     = (cpu.cr0 & 0x10000) != 0;

		if (!isUser && !wp)
			return true;

		Bit8u access = translate_array[
			(table.block.us << 3) | (table.block.wr << 2) |
			(entry.block.us << 1) |  entry.block.wr
		];

		Bit8u ft_index = access | (writing ? 8 : 0) | (isUser ? 4 : 0) | (wp ? 16 : 0);

		if (fault_table[ft_index]) {
			paging.cr2 = lin_addr;
			cpu.exception.which = EXCEPTION_PF;
			cpu.exception.error = 0x01 | (writing ? 0x02 : 0x00) | (isUser ? 0x04 : 0x00);
			return false;
		}
		return true;
	}
  
  bool InitPageForced(Bitu lin_addr) {
      Bitu needs_reset = 0;

      // Auch hier nur einen Lesezugriff für die Rechteprüfung simulieren.
      return InitPage(lin_addr, false, needs_reset);
  }
};

class InitPageUserROHandler : public PageHandler {
public:
	InitPageUserROHandler() {
		flags = PFLAG_INIT | PFLAG_NOCODE;
	}

	// =====================================================
	// Normale Schreibmethoden
	// =====================================================
	void writeb(PhysPt addr, Bitu val) {
		Bitu needs_reset = 0;
		if (InitPage(addr, true, needs_reset)) {
      
      HostPt host = get_tlb_read(addr) + addr;
      host_writeb(host, (Bit8u)(val & 0xff));
      InitPageUpdateLink(needs_reset, addr);
        
      if (addr >= 0xB8000 && addr < 0xC0000) {
          LOG_MSG("B8000-WRITE: addr=%08X val=%02X host=%p phys_page=%08X",
                  (Bitu)addr, (Bit8u)(val & 0xff),
                  (void*)host, (Bitu)(get_tlb_read(addr) ? 0 : 0)); // phys später genauer
      }
		}
	}

	void writew(PhysPt addr, Bitu val) {
		Bitu needs_reset = 0;
		if (InitPage(addr, true, needs_reset)) {  

      HostPt host = get_tlb_read(addr) + addr;
      host_writew(host, (Bit16u)(val & 0xffff));
      InitPageUpdateLink(needs_reset, addr);
      
      if (addr >= 0xB8000 && addr < 0xC0000) {
          LOG_MSG("B8000-WRITE: addr=%08X val=%02X host=%p phys_page=%08X",
                  (Bitu)addr, (Bit16u)(val & 0xffff),
                  (void*)host, (Bitu)(get_tlb_read(addr) ? 0 : 0)); // phys später genauer
      }
		}
	}

	void writed(PhysPt addr, Bitu val) {
		Bitu needs_reset = 0;
		if (InitPage(addr, true, needs_reset)) {
      
      HostPt host = get_tlb_read(addr) + addr;
      host_writed(host, (Bit32u)val);
      InitPageUpdateLink(needs_reset, addr);
      
      if (addr >= 0xB8000 && addr < 0xC0000) {
          LOG_MSG("B8000-WRITE: addr=%08X val=%02X host=%p phys_page=%08X",
                  (Bitu)addr, (Bit32u)val,
                  (void*)host, (Bitu)(get_tlb_read(addr) ? 0 : 0)); // phys später genauer
      }
		}
	}

	// =====================================================
	// Checked-Schreibmethoden
	// =====================================================
	bool writeb_checked(PhysPt addr, Bitu val) {
		if (InitPageCheckOnly(addr, true)) {
			host_writeb(get_tlb_read(addr) + addr, (Bit8u)(val & 0xff));
			return false;
		}
		return true;
	}

	bool writew_checked(PhysPt addr, Bitu val) {
		if (InitPageCheckOnly(addr, true)) {
			host_writew(get_tlb_read(addr) + addr, (Bit16u)(val & 0xffff));
			return false;
		}
		return true;
	}

	bool writed_checked(PhysPt addr, Bitu val) {
		if (InitPageCheckOnly(addr, true)) {
			host_writed(get_tlb_read(addr) + addr, (Bit32u)val);
			return false;
		}
		return true;
	}

	// =====================================================
	// InitPage – korrigierte Version
	// =====================================================
	bool InitPage(Bitu lin_addr, bool writing, Bitu & needs_reset) {
		needs_reset = 0;
		Bitu lin_page = lin_addr >> 12;
		Bitu phys_page;

		if (!paging.enabled) {
			if (lin_page < LINK_START)
				phys_page = paging.firstmb[lin_page];
			else
				phys_page = lin_page;
			PAGING_LinkPage(lin_page, phys_page);
			return true;
		}

		X86PageEntry table;
		X86PageEntry entry;
		InitPageCheckPresence(lin_addr, writing, table, entry);

		bool isUser = ((cpu.cpl & cpu.mpl) == 3);
		bool wp     = (cpu.cr0 & 0x10000) != 0;

		Bit8u access = translate_array[
			(table.block.us << 3) | (table.block.wr << 2) |
			(entry.block.us << 1) |  entry.block.wr
		];

		Bit8u ft_index = access | (writing ? 8 : 0) | (isUser ? 4 : 0) | (wp ? 16 : 0);

		if (GCC_UNLIKELY(fault_table[ft_index])) {
			Bit8u faultcode = 0x01 |
			                  (writing ? 0x02 : 0x00) |
			                  (isUser  ? 0x04 : 0x00);

			PAGING_PageFault(lin_addr,
				(table.block.base << 12) + ((lin_page & 0x3ff) * 4),
				faultcode);

			// Nach dem Fault neu laden
			InitPageCheckPresence(lin_addr, writing, table, entry);

			// Wichtig: isUser und wp nach dem Fault neu bestimmen
			isUser = ((cpu.cpl & cpu.mpl) == 3);
			wp     = (cpu.cr0 & 0x10000) != 0;

			access = translate_array[
				(table.block.us << 3) | (table.block.wr << 2) |
				(entry.block.us << 1) |  entry.block.wr
			];

			ft_index = access | (writing ? 8 : 0) | (isUser ? 4 : 0) | (wp ? 16 : 0);

			// --- kritische Prüfung nach dem Fault ---
      // Damit wird verhindert, dass eine weiterhin schreibgeschützte Seite anschließend
      // über host_writeb(), host_writew() oder host_writed() beschrieben wird.
			if (GCC_UNLIKELY(fault_table[ft_index])) {
				PAGING_UnlinkPages(lin_page, 1);
				return false;
			}
		}

		// Accessed / Dirty Bits setzen (nur wenn Zugriff erlaubt)
		if (!table.block.a) {
			table.block.a = 1;
			phys_writed((paging.base.page << 12) + ((lin_page >> 10) * 4), table.load);
		}
		if (!entry.block.a || (writing && !entry.block.d)) {
			entry.block.a = 1;
			if (writing) entry.block.d = 1;
			phys_writed((table.block.base << 12) + ((lin_page & 0x3ff) * 4), entry.load);
		}

		phys_page = entry.block.base;

		// Mapping-Entscheidung
		Bit8u map_index = access | (isUser ? 4 : 0) | (wp ? 8 : 0);

    // --- Gezielte Diagnose für MS-DOS-Fenster (B8000) ---
    if (lin_addr >= 0xB8000 && lin_addr < 0xC0000) {
        LOG_MSG(
            "B8000-INIT: LIN=%08X writing=%u "
            "isUser=%u wp=%u access=%u map=%u "
            "phys=%08X result=%s "
            "CS:EIP=%04X:%08X CPL=%u MPL=%u",
            (Bitu)lin_addr,
            (unsigned)writing,
            (unsigned)isUser,
            (unsigned)wp,
            (unsigned)access,
            (unsigned)xlat_mapping[map_index & 0x0F],
            (Bitu)(phys_page << 12),
            (xlat_mapping[map_index & 0x0F] == ACMAP_EE) ? "DENIED" :
            (xlat_mapping[map_index & 0x0F] == ACMAP_RE) ? "RO" : "RW",
            (Bitu)SegValue(cs),
            (Bitu)reg_eip,
            (unsigned)cpu.cpl,
            (unsigned)cpu.mpl
        );
    }
    
		switch (xlat_mapping[map_index & 0x0F]) {            
		case ACMAP_RW:
			PAGING_LinkPage(lin_page, phys_page);
			break;

		case ACMAP_RE:
			PAGING_LinkPage_ReadOnly(lin_page, phys_page);
			break;

		case ACMAP_EE:
			PAGING_UnlinkPages(lin_page, 1);
			return false;

		default:
			E_Exit("Invalid paging mapping in InitPageUserROHandler");
			return false;
		}

		return true;
	}

	// =====================================================
	// InitPageCheckOnly
	// =====================================================
	bool InitPageCheckOnly(Bitu lin_addr, bool writing) {
		Bitu lin_page = lin_addr >> 12;

		if (!paging.enabled) {
			Bitu phys_page = (lin_page < LINK_START) ? paging.firstmb[lin_page] : lin_page;
			PAGING_LinkPage(lin_page, phys_page);
			return true;
		}

		X86PageEntry table;
		X86PageEntry entry;

		if (!InitPageCheckPresence_CheckOnly(lin_addr, writing, table, entry))
			return false;

		const bool isUser = ((cpu.cpl & cpu.mpl) == 3);
		const bool wp     = (cpu.cr0 & 0x10000) != 0;

		// Supervisor + WP=0 darf auch auf Read-Only-Seiten schreiben
		if (!isUser && !wp)
			return true;

		Bit8u access = translate_array[
			(table.block.us << 3) | (table.block.wr << 2) |
			(entry.block.us << 1) |  entry.block.wr
		];

		Bit8u ft_index = access | (writing ? 8 : 0) | (isUser ? 4 : 0) | (wp ? 16 : 0);

		if (fault_table[ft_index]) {
			paging.cr2 = lin_addr;
			cpu.exception.which = EXCEPTION_PF;
			cpu.exception.error = 0x01 | (writing ? 0x02 : 0x00) | (isUser ? 0x04 : 0x00);
			return false;
		}
		return true;
	}

  bool InitPageForced(Bitu lin_addr) {
      Bitu needs_reset = 0;

      // TLB initialisieren, ohne einen echten Schreibzugriff auszuführen.
      return InitPage(lin_addr, false, needs_reset);
  }
};

bool PAGING_MakePhysPage(Bitu & page) {
	if (paging.enabled) {
		Bitu d_index=page >> 10;
		Bitu t_index=page & 0x3ff;
		X86PageEntry table;
		table.load=phys_readd((paging.base.page<<12)+d_index*4);
		if (!table.block.p) return false;
		X86PageEntry entry;
		entry.load=phys_readd((table.block.base<<12)+t_index*4);
		if (!entry.block.p) return false;
		page=entry.block.base;
	} else {
		if (page<LINK_START) page=paging.firstmb[page];
		//Else keep it the same
	}
	return true;
}

static InitPageHandler init_page_handler;
static InitPageUserROHandler init_page_handler_userro;

Bitu PAGING_GetDirBase(void) {
	return paging.cr3;
}

bool PAGING_ForcePageInit(Bitu lin_addr) {
    PageHandler * handler = get_tlb_readhandler(lin_addr);

    if (handler == &init_page_handler) {
        return init_page_handler.InitPageForced(lin_addr);
    }
    else if (handler == &init_page_handler_userro) {
        PAGING_UnlinkPages(lin_addr >> 12, 1);
        return init_page_handler_userro.InitPageForced(lin_addr);
    }

    return false;
}

#if defined(USE_FULL_TLB)
void PAGING_InitTLB(void) {
	for (Bitu i=0;i<TLB_SIZE;i++) {
		paging.tlb.read[i]=0;
		paging.tlb.write[i]=0;
		paging.tlb.readhandler[i]=&init_page_handler;
		paging.tlb.writehandler[i]=&init_page_handler;
	}
	paging.links.used=0;
}

void PAGING_ClearTLB(void) {
	Bit32u * entries=&paging.links.entries[0];
	for (;paging.links.used>0;paging.links.used--) {
		Bitu page=*entries++;
		paging.tlb.read[page]=0;
		paging.tlb.write[page]=0;
		paging.tlb.readhandler[page]=&init_page_handler;
		paging.tlb.writehandler[page]=&init_page_handler;
	}
	paging.links.used=0;
}

void PAGING_UnlinkPages(Bitu lin_page,Bitu pages) {
	for (;pages>0;pages--) {
		paging.tlb.read[lin_page]=0;
		paging.tlb.write[lin_page]=0;
		paging.tlb.readhandler[lin_page]=&init_page_handler;
		paging.tlb.writehandler[lin_page]=&init_page_handler;
		lin_page++;
	}
}

void PAGING_MapPage(Bitu lin_page,Bitu phys_page) {
	if (lin_page<LINK_START) {
		paging.firstmb[lin_page]=phys_page;
		paging.tlb.read[lin_page]=0;
		paging.tlb.write[lin_page]=0;
		paging.tlb.readhandler[lin_page]=&init_page_handler;
		paging.tlb.writehandler[lin_page]=&init_page_handler;
	} else {
		PAGING_LinkPage(lin_page,phys_page);
	}
}

void PAGING_LinkPage(Bitu lin_page,Bitu phys_page) {
	PageHandler * handler=MEM_GetPageHandler(phys_page);
	Bitu lin_base=lin_page << 12;
	if (lin_page>=TLB_SIZE || phys_page>=TLB_SIZE) 
		E_Exit("Illegal page");

	if (paging.links.used>=PAGING_LINKS) {
		LOG(LOG_PAGING,LOG_NORMAL)("Not enough paging links, resetting cache");
		PAGING_ClearTLB();
	}

	paging.tlb.phys_page[lin_page]=phys_page;
	if (handler->flags & PFLAG_READABLE) paging.tlb.read[lin_page]=handler->GetHostReadPt(phys_page)-lin_base;
	else paging.tlb.read[lin_page]=0;
	if (handler->flags & PFLAG_WRITEABLE) paging.tlb.write[lin_page]=handler->GetHostWritePt(phys_page)-lin_base;
	else paging.tlb.write[lin_page]=0;

	paging.links.entries[paging.links.used++]=lin_page;
	paging.tlb.readhandler[lin_page]=handler;
	paging.tlb.writehandler[lin_page]=handler;
}

void PAGING_LinkPage_ReadOnly(Bitu lin_page,Bitu phys_page) {
	PageHandler * handler=MEM_GetPageHandler(phys_page);
	Bitu lin_base=lin_page << 12;
	if (lin_page>=TLB_SIZE || phys_page>=TLB_SIZE) 
		E_Exit("Illegal page");

	if (paging.links.used>=PAGING_LINKS) {
		LOG(LOG_PAGING,LOG_NORMAL)("Not enough paging links, resetting cache");
		PAGING_ClearTLB();
	}

	paging.tlb.phys_page[lin_page]=phys_page;
	if (handler->flags & PFLAG_READABLE) paging.tlb.read[lin_page]=handler->GetHostReadPt(phys_page)-lin_base;
	else paging.tlb.read[lin_page]=0;
	paging.tlb.write[lin_page]=0;

	paging.links.entries[paging.links.used++]=lin_page;
	paging.tlb.readhandler[lin_page]=handler;
	paging.tlb.writehandler[lin_page]=&init_page_handler_userro;
}

#else

static INLINE void InitTLBInt(tlb_entry *bank) {
 	for (Bitu i=0;i<TLB_SIZE;i++) {
		bank[i].read=0;
		bank[i].write=0;
		bank[i].readhandler=&init_page_handler;
		bank[i].writehandler=&init_page_handler;
 	}
}

void PAGING_InitTLBBank(tlb_entry **bank) {
	*bank = (tlb_entry *)malloc(sizeof(tlb_entry)*TLB_SIZE);
	if(!*bank) E_Exit("Out of Memory");
	InitTLBInt(*bank);
}

void PAGING_InitTLB(void) {
	InitTLBInt(paging.tlbh);
 	paging.links.used=0;
}

void PAGING_ClearTLB(void) {
	Bit32u * entries=&paging.links.entries[0];
	for (;paging.links.used>0;paging.links.used--) {
		Bitu page=*entries++;
		tlb_entry *entry = get_tlb_entry(page<<12);
		entry->read=0;
		entry->write=0;
		entry->readhandler=&init_page_handler;
		entry->writehandler=&init_page_handler;
	}
	paging.links.used=0;
}

void PAGING_UnlinkPages(Bitu lin_page,Bitu pages) {
	for (;pages>0;pages--) {
		tlb_entry *entry = get_tlb_entry(lin_page<<12);
		entry->read=0;
		entry->write=0;
		entry->readhandler=&init_page_handler;
		entry->writehandler=&init_page_handler;
		lin_page++;
	}
}

void PAGING_MapPage(Bitu lin_page,Bitu phys_page) {
	if (lin_page<LINK_START) {
		paging.firstmb[lin_page]=phys_page;
		paging.tlbh[lin_page].read=0;
		paging.tlbh[lin_page].write=0;
		paging.tlbh[lin_page].readhandler=&init_page_handler;
		paging.tlbh[lin_page].writehandler=&init_page_handler;
	} else {
		PAGING_LinkPage(lin_page,phys_page);
	}
}

void PAGING_LinkPage(Bitu lin_page,Bitu phys_page) {
	PageHandler * handler=MEM_GetPageHandler(phys_page);
	Bitu lin_base=lin_page << 12;
	if (lin_page>=(TLB_SIZE*(TLB_BANKS+1)) || phys_page>=(TLB_SIZE*(TLB_BANKS+1))) 
		E_Exit("Illegal page");

	if (paging.links.used>=PAGING_LINKS) {
		LOG(LOG_PAGING,LOG_NORMAL)("Not enough paging links, resetting cache");
		PAGING_ClearTLB();
	}

	tlb_entry *entry = get_tlb_entry(lin_base);
	entry->phys_page=phys_page;
	if (handler->flags & PFLAG_READABLE) entry->read=handler->GetHostReadPt(phys_page)-lin_base;
	else entry->read=0;
	if (handler->flags & PFLAG_WRITEABLE) entry->write=handler->GetHostWritePt(phys_page)-lin_base;
	else entry->write=0;

 	paging.links.entries[paging.links.used++]=lin_page;
	entry->readhandler=handler;
	entry->writehandler=handler;
}

void PAGING_LinkPage_ReadOnly(Bitu lin_page,Bitu phys_page) {
	PageHandler * handler=MEM_GetPageHandler(phys_page);
	Bitu lin_base=lin_page << 12;
	if (lin_page>=(TLB_SIZE*(TLB_BANKS+1)) || phys_page>=(TLB_SIZE*(TLB_BANKS+1))) 
		E_Exit("Illegal page");

	if (paging.links.used>=PAGING_LINKS) {
		LOG(LOG_PAGING,LOG_NORMAL)("Not enough paging links, resetting cache");
		PAGING_ClearTLB();
	}

	tlb_entry *entry = get_tlb_entry(lin_base);
	entry->phys_page=phys_page;
	if (handler->flags & PFLAG_READABLE) entry->read=handler->GetHostReadPt(phys_page)-lin_base;
	else entry->read=0;
	entry->write=0;

 	paging.links.entries[paging.links.used++]=lin_page;
	entry->readhandler=handler;
	entry->writehandler=&init_page_handler_userro;
}

#endif


void PAGING_SetDirBase(Bitu cr3) {
	paging.cr3=cr3;
	
	paging.base.page=cr3 >> 12;
	paging.base.addr=cr3 & ~4095;
//	LOG(LOG_PAGING,LOG_NORMAL)("CR3:%X Base %X",cr3,paging.base.page);
	if (paging.enabled) {
		PAGING_ClearTLB();
	}
}

void PAGING_Enable(bool enabled) {
	/* If paging is disabled, we work from a default paging table */
	if (paging.enabled==enabled) return;
	paging.enabled=enabled;
	if (enabled) {
		if (GCC_UNLIKELY(cpudecoder==CPU_Core_Simple_Run)) {
//			LOG_MSG("CPU core simple won't run this game,switching to normal");
			cpudecoder=CPU_Core_Normal_Run;
			CPU_CycleLeft+=CPU_Cycles;
			CPU_Cycles=0;
		}
//		LOG(LOG_PAGING,LOG_NORMAL)("Enabled");
		PAGING_SetDirBase(paging.cr3);
	}
	PAGING_ClearTLB();
}

bool PAGING_Enabled(void) {
	return paging.enabled;
}

class PAGING:public Module_base{
public:
	PAGING(Section* configuration):Module_base(configuration){
		/* Setup default Page Directory, force it to update */
		paging.enabled=false;
		PAGING_InitTLB();
		Bitu i;
		for (i=0;i<LINK_START;i++) {
			paging.firstmb[i]=i;
		}
		pf_queue.used=0;
	}
	~PAGING(){}
};

static PAGING* test;
void PAGING_Init(Section * sec) {
	test = new PAGING(sec);
}
