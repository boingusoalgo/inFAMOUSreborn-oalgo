/* Builds the runtime's cellSaveData.c on its own and prints the save list it would hand the game,
 * one "DIR <name>" line per directory, for test_harness.py. Usage: savedata_list <sortType> <sortOrder>
 * with SAVEDATA_ROOT (and optionally SAVEDATA_FIRST) set. The symbols below are the rest of the
 * runtime that the file links against; the list code never calls them. */
#include "../../ps3recomp/libs/system/cellSaveData.c"

ps3_guest_caller_fn g_ps3_guest_caller;
int g_resv_store_active; uint32_t g_ww_hi, g_ww_lo; uint8_t* vm_base; uint32_t ppu_vm_size;
void ppu_resv_break_store(uint64_t ea) { (void)ea; }
void ps3_ww_report_inline(uint32_t addr, uint64_t val, int width) { (void)addr; (void)val; (void)width; }
int  spu_coh_is_reserved(uint32_t addr) { (void)addr; return 0; }
void spu_coh_notify_write(uint32_t addr) { (void)addr; }
void spu_lockline_lock(void) {}
void spu_lockline_unlock(void) {}
void ps3_hle_register_ctx(uint32_t nid, const char* name, void (*fn)(ppu_context*)) { (void)nid; (void)name; (void)fn; }

int main(int argc, char** argv)
{
    CellSaveDataDirList list[16];
    u32 n = enumerate_save_dirs("BLES00000_INFAMOUS", list, 16,
                                argc > 1 ? (u32)atoi(argv[1]) : 0, argc > 2 ? (u32)atoi(argv[2]) : 0);
    for (u32 i = 0; i < n && i < 16; i++) printf("DIR %s\n", list[i].dirName);
    return 0;
}
