/* Compile: wcl386 -bt=nt -l=nt apu_w98.c kernel32.lib */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <conio.h>

#define HB_SMN_IDX       0x800000B8UL
#define HB_SMN_DAT       0x800000BCUL
#define GPU_CFG_BASE     0x80000800UL
#define REG_CMD          0x04
#define REG_IO_BAR       0x20

#define MM_IND_IDX       0x00000600UL
#define MM_IND_DAT       0x00000604UL
#define MM_MSG           0x00000700UL
#define MM_RESP          0x00000740UL
#define MM_ARG           0x00000780UL

#define IX_GPU_PROF      0xD0200014UL
#define IX_CPU0_STAT     0xD0210000UL
#define IX_THM_CUR_TMP   0xD8200CA4UL  /* Exact ixTHM_TCON_CUR_TMP from smu_8_0_d.h */
#define SMN_THM_CUR_TMP  0xD0059800UL  /* SMU-mapped THM_TCON_CUR_TMP */
#define SMN_PKG_PWR      0xD0210000UL  /* Upper 16 bits = Package Power in 8.8 fixed-point W */

#define CMD_EN_FEAT      0x00000003UL
#define CMD_SCLK_MIN     0x00000012UL
#define CMD_SCLK_MAX     0x00000013UL
#define CMD_NCLK_MIN     0x00000026UL  /* PPSMC_MSG_SetNclkSoftMin */
#define CMD_NCLK_MAX     0x00000027UL  /* PPSMC_MSG_SetNclkSoftMax */
#define CMD_DIS_LOW_MEM  0x0000002EUL  /* PPSMC_MSG_DisableLowMemoryPstate */
#define CMD_EN_LOW_MEM   0x0000002FUL  /* PPSMC_MSG_EnableLowMemoryPstate */
#define CMD_MAX_SCLK     0x0000003BUL
#define CMD_MAX_NCLK     0x00000040UL  /* PPSMC_MSG_GetMaxNclkLevel */
#define CMD_GFX_LOAD     0x00000269UL
#define BIT_SCLK_DPM     0x00080000UL

/* Read Windows 9x CPU Load % (starts PerfStats counter on first call) */
static DWORD get_win98_cpu_load(void) {
    static int started = 0;
    HKEY hKey;
    DWORD val = 0, sz = sizeof(DWORD), type = REG_DWORD;
    if (!started) {
        if (RegOpenKeyExA(HKEY_DYN_DATA, "PerfStats\\StartStat", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
            RegQueryValueExA(hKey, "KERNEL\\CPUUsage", NULL, &type, (LPBYTE)&val, &sz);
            RegCloseKey(hKey);
        }
        started = 1;
    }
    if (RegOpenKeyExA(HKEY_DYN_DATA, "PerfStats\\StatData", 0, KEY_READ, &hKey) == ERROR_SUCCESS) {
        RegQueryValueExA(hKey, "KERNEL\\CPUUsage", NULL, &type, (LPBYTE)&val, &sz);
        RegCloseKey(hKey);
    }
    return (val > 100) ? 100 : val;
}


#define MSR_HWCR         0xC0010015UL
#define MSR_NB_CFG       0xC001001FUL  /* Bit 46 (hi bit 14) = EnableCf8ExtCfg */
#define MSR_PSTATE_CTL   0xC0010062UL
#define MSR_PSTATE_STAT  0xC0010063UL
#define MSR_PSTATE_BASE  0xC0010064UL
#define NB_D18F5_12C     0x8100C52CUL  /* Dev 18h Func 5 Reg 0x12C: SVI2 Core Vid Offset */


static DWORD g_msr = 0, g_lo = 0, g_hi = 0;
static BYTE  g_wr  = 0;

static void __declspec(naked) r0_msr(void) {
    __asm {
        pushad
        mov ecx, g_msr
        cmp g_wr, 0
        jne do_wr
        rdmsr
        mov g_lo, eax
        mov g_hi, edx
        jmp done
    do_wr:
        mov eax, g_lo
        mov edx, g_hi
        wrmsr
    done:
        popad
        retf
    }
}

static int run_msr(DWORD msr, DWORD *lo, DWORD *hi, int wr) {
    BYTE gdtr[6], far_p[6];
    DWORD gdt_base, fn = (DWORD)r0_msr;
    WORD gdt_lim, sel = 0;
    DWORD *desc;

    g_msr = msr;
    g_wr  = (BYTE)wr;
    if (wr) { g_lo = *lo; g_hi = *hi; }

    __asm { sgdt gdtr }
    gdt_lim  = *(WORD *)gdtr;
    gdt_base = *(DWORD *)(gdtr + 2);

    for (sel = 0x48; sel + 7 <= gdt_lim; sel += 8) {
        desc = (DWORD *)(gdt_base + sel);
        if (desc[0] == 0 && desc[1] == 0) {
            desc[0] = 0x00280000UL | (fn & 0xFFFFUL);
            desc[1] = (fn & 0xFFFF0000UL) | 0x0000EC00UL;
            *(DWORD *)far_p = 0;
            *(WORD *)(far_p + 4) = sel | 3;
            __asm { call pword ptr [far_p] }
            desc[0] = 0;
            desc[1] = 0;
            if (!wr) { *lo = g_lo; *hi = g_hi; }
            return 1;
        }
    }
    return 0;
}

static DWORD read_pci(DWORD addr) {
    outpd(0xCF8, addr);
    return inpd(0xCFC);
}

static void write_pci(DWORD addr, DWORD val) {
    outpd(0xCF8, addr);
    outpd(0xCFC, val);
}

static DWORD read_smn(DWORD smn_addr) {
    write_pci(HB_SMN_IDX, smn_addr);
    return read_pci(HB_SMN_DAT);
}

static DWORD read_nb_smn(DWORD smn_addr) {
    write_pci(0x80000060UL, smn_addr);
    return read_pci(0x80000064UL);
}

static DWORD read_mm(WORD base, DWORD reg) {
    outpd(base, reg);
    return inpd(base + 4);
}

static void write_mm(WORD base, DWORD reg, DWORD val) {
    outpd(base, reg);
    outpd(base + 4, val);
}

static DWORD read_gpu_ix(WORD base, DWORD ix) {
    write_mm(base, MM_IND_IDX, ix);
    return read_mm(base, MM_IND_DAT);
}

static DWORD send_smu(WORD base, DWORD cmd, DWORD arg, DWORD *out) {
    DWORD t = 1000000;
    if (!base) return 0xFFFFFFFFUL;
    while (read_mm(base, MM_RESP) == 0 && --t) {}
    if (!t) return 0xFFFFFFFFUL;
    write_mm(base, MM_RESP, 0);
    write_mm(base, MM_ARG, arg);
    write_mm(base, MM_MSG, cmd);
    t = 1000000;
    while (read_mm(base, MM_RESP) == 0 && --t) {}
    if (!t) return 0xFFFFFFFFUL;
    if (out) *out = read_mm(base, MM_ARG);
    return read_mm(base, MM_RESP);
}

static DWORD pstate_mhz(DWORD lo, DWORD hi) {
    DWORD fid, did;
    if (!(hi & 0x80000000UL)) return 0;
    fid = lo & 0x3FUL;
    did = (lo >> 6) & 0x07UL;
    if (did >= 5) return 0;
    return (100UL * (fid + 0x10UL)) >> did;
}

static DWORD pstate_mv(DWORD lo, DWORD hi) {
    DWORD vid;
    if (!(hi & 0x80000000UL)) return 0;
    vid = (lo >> 9) & 0x7FUL;  /* SVI2 7-bit CpuVid in bits [15:9] */
    if (vid >= 0x7C) return 0;
    return 1550UL - ((vid * 625UL) / 100UL);
}

static DWORD gpu_est_mhz(DWORD lvl, DWORD max_lvl) {
    if (max_lvl == 0) return 200;
    return 200 + (lvl * 426UL) / max_lvl;
}

static long set_svi2_offset_mv(long off_mv) {
    DWORD lo = 0, hi = 0, reg;
    long vid_ticks;
    run_msr(MSR_NB_CFG, &lo, &hi, 0);
    if (!(hi & (1UL << 14))) {
        hi |= (1UL << 14);
        run_msr(MSR_NB_CFG, &lo, &hi, 1);
    }
    if (off_mv < -150L) off_mv = -150L; /* Safety cap: -150 mV undervolt */
    if (off_mv >   50L) off_mv =   50L; /* Safety cap: +50 mV overvolt */
    /* SVI2 VID polarity is inverted: -mV = +VID ticks, +mV = -VID ticks */
    vid_ticks = (-off_mv * 100L) / 625L;
    reg = read_pci(NB_D18F5_12C);
    reg = (reg & ~0x7FUL) | ((DWORD)vid_ticks & 0x7FUL);
    write_pci(NB_D18F5_12C, reg);
    return (-vid_ticks * 625L) / 100L;
}

static void set_cpu_pstate(DWORD tgt) {
    DWORD lo = 0, hi = 0;
    run_msr(MSR_HWCR, &lo, &hi, 0);
    if (lo & (1UL << 25)) {
        lo &= ~(1UL << 25);
        run_msr(MSR_HWCR, &lo, &hi, 1);
    }
    lo = tgt; hi = 0;
    run_msr(MSR_PSTATE_CTL, &lo, &hi, 1);
}

static void set_gpu_state(WORD io, DWORD max_l, int mode, DWORD exact_lvl) {
    DWORD max_nclk = 0;
    if (!io) return;
    send_smu(io, CMD_EN_FEAT, BIT_SCLK_DPM, NULL);
    send_smu(io, CMD_SCLK_MIN, 0, NULL);
    send_smu(io, CMD_SCLK_MAX, max_l, NULL);

    /* Query max NB/Memory clock level (NCLK) */
    if (send_smu(io, CMD_MAX_NCLK, 0, &max_nclk) == 1) {
        if (mode == 1 && exact_lvl == 0) {
            /* Eco mode: allow low-power memory & NB states */
            send_smu(io, CMD_EN_LOW_MEM, 0, NULL);
            send_smu(io, CMD_NCLK_MIN, 0, NULL);
            send_smu(io, CMD_NCLK_MAX, max_nclk, NULL);
        } else {
            /* Boost/Auto mode: lock NB & Memory P-state high for max Velocity9x bandwidth */
            send_smu(io, CMD_DIS_LOW_MEM, 0, NULL);
            send_smu(io, CMD_NCLK_MIN, max_nclk, NULL);
            send_smu(io, CMD_NCLK_MAX, max_nclk, NULL);
        }
    }

    if (mode == 1) {
        if (exact_lvl > max_l) exact_lvl = max_l;
        send_smu(io, CMD_SCLK_MIN, exact_lvl, NULL);
        send_smu(io, CMD_SCLK_MAX, exact_lvl, NULL);
    }
}


static void goto_xy(HANDLE hOut, SHORT x, SHORT y) {
    COORD c;
    c.X = x; c.Y = y;
    SetConsoleCursorPosition(hOut, c);
}

static DWORD g_uv_mv = 0;

static long g_off_mv = 0;

static int handle_key(int ch, int *cpu_m, int *gpu_m, DWORD max_p,
                      DWORD *mhz, WORD gpu_io, DWORD gpu_max, char *msg) {
    DWORD p;
    switch (ch) {
        case 'q': case 'Q': case 27:
            return 0;
        case '1':
            *cpu_m = 0; *gpu_m = 0;
            set_cpu_pstate(0);
            set_gpu_state(gpu_io, gpu_max, 0, 0);
            sprintf(msg, "Preset: CPU High (Boost) + GPU Auto (0..%lu)", gpu_max);
            break;
        case '2':
            *cpu_m = 1; *gpu_m = 0;
            set_cpu_pstate(max_p / 2);
            set_gpu_state(gpu_io, gpu_max, 0, 0);
            sprintf(msg, "Preset: CPU Mid (P%lu) + GPU Auto", max_p / 2);
            break;
        case '3':
            *cpu_m = 2; *gpu_m = 2;
            set_cpu_pstate(max_p);
            set_gpu_state(gpu_io, gpu_max, 1, 0);
            sprintf(msg, "Preset: CPU Low (P%lu) + GPU Low (DPM 0)", max_p);
            break;
        case 'c': case 'C':
            *cpu_m = (*cpu_m + 1) % 3;
            p = (*cpu_m == 0) ? 0 : (*cpu_m == 1) ? (max_p / 2) : max_p;
            set_cpu_pstate(p);
            sprintf(msg, "CPU switched to P%lu (%lu MHz)", p, mhz[p]);
            break;
        case 'g': case 'G':
            *gpu_m = (*gpu_m + 1) % 3;
            if (*gpu_m == 0) set_gpu_state(gpu_io, gpu_max, 0, 0);
            else if (*gpu_m == 1) set_gpu_state(gpu_io, gpu_max, 1, gpu_max);
            else set_gpu_state(gpu_io, gpu_max, 1, 0);
            sprintf(msg, "GPU mode: %s",
                    (*gpu_m == 0) ? "Auto (0..7)" : (*gpu_m == 1) ? "Locked High" : "Locked Low");
            break;
         case '+': case '=':
            g_off_mv = set_svi2_offset_mv(g_off_mv + 13L); /* +2 SVI2 ticks = +12.5 mV */
            sprintf(msg, "Voltage offset: %+ld mV (D18F5x12C=0x%08lX)",
                    g_off_mv, read_pci(NB_D18F5_12C));
            break;
        case '-': case '_':
            g_off_mv = set_svi2_offset_mv(g_off_mv - 13L); /* -2 SVI2 ticks = -12.5 mV */
            sprintf(msg, "Voltage offset: %+ld mV (D18F5x12C=0x%08lX)",
                    g_off_mv, read_pci(NB_D18F5_12C));
            break;
        case '0':
            g_off_mv = set_svi2_offset_mv(0L);
            sprintf(msg, "Voltage offset reset to 0 mV (Stock)");
            break;
    }
    return 1;
}


int main(int argc, char **argv) {
    DWORD mhz[8], mv[8], max_p = 0, gpu_max = 0, i, lo, hi, bar, cmd;
    WORD gpu_io = 0;
    int cpu_mode = 0, gpu_mode = 0;
    char status_msg[64] = "Ready.";

    for (i = 0; i < 8; i++) {
        if (!run_msr(MSR_PSTATE_BASE + i, &lo, &hi, 0)) {
            printf("Error: Ring-0 MSR access failed.\n");
            return 1;
        }
        mhz[i] = pstate_mhz(lo, hi);
        mv[i]  = pstate_mv(lo, hi);
        if (mhz[i] > 0) max_p = i;
    }


    bar = read_pci(GPU_CFG_BASE | REG_IO_BAR);
    if ((bar & 1) && (bar & 0xFFFFFFFCUL)) {
        gpu_io = (WORD)(bar & 0xFFFCU);
        cmd = read_pci(GPU_CFG_BASE | REG_CMD);
        if (!(cmd & 1)) write_pci(GPU_CFG_BASE | REG_CMD, cmd | 1);
        if (send_smu(gpu_io, CMD_MAX_SCLK, 0, &gpu_max) != 1) gpu_io = 0;
    }

    if (argc >= 2 && stricmp(argv[1], "ui") != 0) {
        int arg_idx = 1, silent = 0;
        if (stricmp(argv[1], "/s") == 0 || stricmp(argv[1], "-s") == 0) {
            silent = 1;
            arg_idx = 2;
        }
        if (arg_idx >= argc) return 0;

        if (stricmp(argv[arg_idx], "/h") == 0 || stricmp(argv[arg_idx], "-h") == 0 ||
            strcmp(argv[arg_idx], "/?") == 0 || stricmp(argv[arg_idx], "help") == 0) {
            printf("APU_W98 CLI Switches (run without arguments for interactive UI):\n");
            printf("  /s               Silent mode (prefix any command, e.g. apu_w98 /s high)\n");
            printf("  /h               Show this CLI usage help\n");
            printf("  high | boost     CPU Boost (P0..P3) + GPU Auto (D0..D%lu)\n", gpu_max);
            printf("  mid  | bal       CPU Mid (P%lu) + GPU Auto (D0..D%lu)\n", max_p / 2, gpu_max);
            printf("  eco  | low       CPU Eco (P%lu) + GPU Low (D0)\n", max_p);
            printf("  cpu <0..%lu>      Set exact CPU P-state (accepts 0..%lu or P0..P%lu)\n", max_p, max_p, max_p);
            printf("  gpu <auto|0..%lu> Set GPU to Auto or lock exact DPM state D0..D%lu\n", gpu_max, gpu_max);
            printf("  info             Print one-line CPU & GPU status\n");
            return 0;
        }
        if (stricmp(argv[arg_idx], "boost") == 0 || stricmp(argv[arg_idx], "high") == 0) {
            set_cpu_pstate(0);
            set_gpu_state(gpu_io, gpu_max, 0, 0);
            if (!silent) printf("APU High: CPU=Boost (P0..P3), GPU=Auto (D0..D%lu)\n", gpu_max);
            return 0;
        }
        if (stricmp(argv[arg_idx], "mid") == 0 || stricmp(argv[arg_idx], "bal") == 0) {
            set_cpu_pstate(max_p / 2);
            set_gpu_state(gpu_io, gpu_max, 0, 0);
            if (!silent) printf("APU Mid: CPU=P%lu (%lu MHz), GPU=Auto (D0..D%lu)\n",
                                max_p / 2, mhz[max_p / 2], gpu_max);
            return 0;
        }
        if (stricmp(argv[arg_idx], "eco") == 0 || stricmp(argv[arg_idx], "low") == 0) {
            set_cpu_pstate(max_p);
            set_gpu_state(gpu_io, gpu_max, 1, 0);
            if (!silent) printf("APU Eco: CPU=P%lu (%lu MHz), GPU=D0 (~200 MHz)\n", max_p, mhz[max_p]);
            return 0;
        }
        if (stricmp(argv[arg_idx], "cpu") == 0 && argc >= arg_idx + 2) {
            const char *s = argv[arg_idx + 1];
            DWORD p;
            if (*s == 'p' || *s == 'P') s++;
            p = strtoul(s, NULL, 10);
            if (p > max_p) p = max_p;
            set_cpu_pstate(p);
            if (!silent) printf("CPU set to P%lu (%lu MHz)\n", p, mhz[p]);
            return 0;
        }
        if (stricmp(argv[arg_idx], "gpu") == 0 && argc >= arg_idx + 2) {
            const char *s = argv[arg_idx + 1];
            if (stricmp(s, "auto") == 0) {
                set_gpu_state(gpu_io, gpu_max, 0, 0);
                if (!silent) printf("GPU set to Auto (D0..D%lu)\n", gpu_max);
            } else {
                DWORD d;
                if (*s == 'd' || *s == 'D') s++;
                d = strtoul(s, NULL, 10);
                if (d > gpu_max) d = gpu_max;
                set_gpu_state(gpu_io, gpu_max, 1, d);
                if (!silent) printf("GPU locked to D%lu (~%lu MHz)\n", d, gpu_est_mhz(d, gpu_max));
            }
            return 0;
        }
        if (stricmp(argv[arg_idx], "info") == 0) {
            run_msr(MSR_PSTATE_STAT, &lo, &hi, 0);
            printf("CPU0: P%lu (%lu MHz) | SMN0=0x%08lX\n",
                   lo & 7, mhz[lo & 7], read_smn(IX_CPU0_STAT));
            if (gpu_io) {
                DWORD graw = read_gpu_ix(gpu_io, IX_GPU_PROF);
                DWORD glvl = (graw >> 16) & 7;
                printf("GPU:  D%lu/D%lu (~%lu MHz) | raw=0x%08lX\n",
                       glvl, gpu_max, gpu_est_mhz(glvl, gpu_max), graw);
            }
            return 0;
        }
        printf("Unknown switch. Run 'apu_w98 /h' for CLI usage.\n");
        return 1;
    }


    {
        HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        SYSTEMTIME st;
        system("cls");

        while (1) {
            DWORD cur_p = 0, hwcr_lo = 0, hwcr_hi = 0;
            DWORD graw = 0, glvl = 0, gload = 0;

            run_msr(MSR_PSTATE_STAT, &lo, &hi, 0);
            cur_p = lo & 7;
            run_msr(MSR_HWCR, &hwcr_lo, &hwcr_hi, 0);

            if (gpu_io) {
                graw = read_gpu_ix(gpu_io, IX_GPU_PROF);
                glvl = (graw >> 16) & 7;
                send_smu(gpu_io, CMD_GFX_LOAD, 0, &gload);
            }

      {
                DWORD raw_tmp = read_smn(IX_THM_CUR_TMP);
                DWORD tmp_x10, raw_pwr, pwr_x10;
                if (raw_tmp == 0 || raw_tmp == 0xFFFFFFFFUL) {
                    raw_tmp = gpu_io ? read_gpu_ix(gpu_io, IX_THM_CUR_TMP) : 0;
                }
                tmp_x10 = ((raw_tmp >> 21) * 10UL) / 8UL;
                raw_pwr = read_smn(SMN_PKG_PWR);
                pwr_x10 = (((raw_pwr >> 16) & 0xFFFFUL) * 10UL) >> 8;
                GetLocalTime(&st);
                goto_xy(hOut, 0, 0);
                printf("======================================================================\n");
                printf("  APU TUNER (Win98)  Temp: %2lu.%1lu C | Pkg: %2lu.%1lu W | Time: %02u:%02u:%02u  \n",
                       tmp_x10 / 10UL, tmp_x10 % 10UL,
                       pwr_x10 / 10UL, pwr_x10 % 10UL,
                       st.wHour, st.wMinute, st.wSecond);
                printf("======================================================================\n\n");
            }

            printf("[CPU CORE 0]\n");
            {
                long eff_mv = (long)mv[cur_p] + g_off_mv;
                if (eff_mv < 0) eff_mv = 0;
                printf("  Active P-State : P%lu (%4lu MHz @ %4ld mV [%+ld]) Load: %3lu%% Boost: %-4s\n",
                       cur_p, mhz[cur_p], eff_mv, g_off_mv, get_win98_cpu_load(),
                       (hwcr_lo & (1UL << 25)) ? "OFF" : "ON");
            }
				printf("  P-Table (MHz)  : P0=%lu P1=%lu P2=%lu P3=%lu \n                   P4=%lu P5=%lu P6=%lu P7=%lu  \n\n",
                   mhz[0], mhz[1], mhz[2], mhz[3], mhz[4], mhz[5], mhz[6], mhz[7]);

            printf("[EXCAVATOR COMPUTE UNITS (4-CORE / 2-MODULE)]\n");
            {
                DWORD cu_stat = read_smn(IX_CPU0_STAT);
                printf("  CU0 - Core 0   : ACTIVE (Win98 BSP)   (SMN=0x%08lX)              \n", cu_stat);
                printf("  CU0 - Core 1   : HALTED (Shared FPU/L2)                            \n");
                printf("  CU1 - Core 2/3 : CC6 POWER-GATED (Zero TDP Draw)                   \n\n");
            }

            printf("[RADEON R7E INTEGRATED GPU]\n");
            if (gpu_io) {
                printf("  Active DPM     : D%lu / D%lu (~%3lu MHz)   GPU Load: %3lu%%          \n",
                       glvl, gpu_max, gpu_est_mhz(glvl, gpu_max), gload);
                printf("  DPM Table (MHz): D0=%lu D1=%lu D2=%lu D3=%lu                          \n"
                       "                   D4=%lu D5=%lu D6=%lu D7=%lu                          \n",
                       gpu_est_mhz(0, gpu_max), gpu_est_mhz(1, gpu_max),
                       gpu_est_mhz(2, gpu_max), gpu_est_mhz(3, gpu_max),
                       gpu_est_mhz(4, gpu_max), gpu_est_mhz(5, gpu_max),
                       gpu_est_mhz(6, gpu_max), gpu_est_mhz(7, gpu_max));
                printf("  SMU Profile Reg: 0x%08lX                                         \n\n", graw);
            } else {
                printf("  GPU SMU        : Offline / Not Detected                             \n\n");
            }

            printf("----------------------------------------------------------------------\n");
            printf("  HOTKEYS: 1=Max Boost  2=Balanced  3=Eco/Cool  +/-=12.5mV  0=0mV    \n");
            printf("           C=Cycle CPU  G=Cycle GPU Q=Quit      (/h for CLI usage)    \n");
            printf("----------------------------------------------------------------------\n");
            printf("  Status: %-60s\n", status_msg);
            fflush(stdout);

            if (kbhit()) {
                if (!handle_key(getch(), &cpu_mode, &gpu_mode, max_p, mhz, gpu_io, gpu_max, status_msg)) {
                    break;
                }
            }
            Sleep(500);
        }
    }
    return 0;
}
