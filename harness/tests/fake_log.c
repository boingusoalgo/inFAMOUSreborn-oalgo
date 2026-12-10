/* fake_log.c -- prints telemetry lines with the exact printf formats of the old port, so the log
 * parser is tested against the real line shapes. Formats copied from:
 *   [FRAMEPCT], [RFBOUND], [FRAME78], [ABFPS], [GPUPROF], [PERF]   ps3recomp/libs/video/rsx_d3d12_backend.c
 *   [LANEPROF]                                                  ps3recomp/runtime/spu/spurs_policy.c
 *   [TELEM]                                                     ps3recomp/runtime/ppu/ppu_loader.cpp
 *   [SPURS-TELEM]                                               ps3recomp/libs/spurs/cellSpurs.c
 * If one of those formats changes, update it here too (harness/tests/test_harness.py runs this).
 *
 *   fake_log <windows> <frame_ms> <taskwait_ms> <fence_ms>
 */
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv)
{
    const int nwin = argc > 1 ? atoi(argv[1]) : 10;
    const double fms = argc > 2 ? atof(argv[2]) : 20.0, tw = argc > 3 ? atof(argv[3]) : 6.0, fence = argc > 4 ? atof(argv[4]) : 3.0;
    printf("[CPU] v242B AVX2 build, CPU feature level 2 (2 = AVX2/FMA/BMI2, 1 = SSE4.1 only)\n");
    printf("[settings] v194 settings.ini: 4 values loaded\n");
    printf("[FRAMEPCT] v225A frame-time telemetry on: SPIKE_MS %d, SPIKE_MAX %d, HITCH_MS %.0f%c", 25, 400, 250.0, 10);
    for (int i = 0; i < nwin; i++) {
        const double qms = 5000.0 * (i + 1) + 40000.0;
        const double wall = 300.0 * fms;
        const double s149 = fms - 0.5, s296 = fms * 1.6, s297 = fms * 1.7, s298 = fms * 1.8, s299 = fms * 2.5;
        const double low1 = 3000.0 / (s297 + s298 + s299);
        char fl[1024]; int fq = snprintf(fl, sizeof fl, "[FRAMEPCT] t=%.1f 300 frames: avg %.2f fps, p50 %.2f ms, p99 %.2f ms, 1%% low %.1f fps, 0.1%% low %.1f fps,"
                        " >20ms %d, >25ms %d, >33ms %d, worst %.1f ms | >25ms by:%s | abx 0x%X",
                qms / 1000.0, 300000.0 / wall, s149, s296, low1, 1000.0 / s299, 40, 6, 1, s299,
                " gpu 2 fifo 4", 0u);
        snprintf(fl + fq, sizeof fl - (size_t)fq, " | means ms: gpu %.2f rcpu %.2f (pso %.2f tex %.2f) idle %.2f fifo-wait-render %.2f vs %.2f io-main %.2f tw(all) %.2f"
                        " guest-max-gap %.1f fios(all) %.2f fs(all) %.2f, guest fps %.1f%c",
                4.1, 9.5, 0.2, 0.3, 5.0, 1.2, 0.0, 0.1, tw, fms * 1.1, 0.4, 0.2, 1000.0 / fms, 10);
        fputs(fl, stdout);
        const double a[12] = { fms, fence, 1.0, fence - 1.5, 0.5, 0.0, 0.4, 0.1, 9.5, 4.1, 5.0, tw };
        printf("[RFBOUND] v243C 300 world frames: main-bound %d | rsx-direct %d | fifo-walk %d | rf-saturated %d | means ms: frame %.2f"
                        " fence %.2f (walk %.2f rf %.2f gpu %.2f other %.2f) fifo-wait rf %.2f gpu %.2f | rf exec %.2f gpuwait %.2f idle %.2f | tw(all) %.2f | abx 0x%X phase %d%c",
                200, 60, 40, 12, a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7], a[8], a[9], a[10], a[11], 0u, 0, 10);
        printf("[FRAME78] 300 world frames: %.2f fps, mean %.2f ms, p95 %s%u ms, render CPU %.2f ms, GPU wait %.2f ms, SRV writes %.0f/frame, depth conversions %.1f/frame\n",
               1000.0 / fms, fms, "<", 31u, 9.5, 4.1, 1234.0, 3.0);
        if (i % 2 == 1) {
            const long long w = 2;
            printf("%s (ab %d)\n", "[LANEPROF] w2: 1200 runs (900 busy), lane time 7400 ms (busy runs 7000 ms, 7777 us/busy run) | dma 12.0%/300k atom 6.5%/120k rdch 1.0%/50k wrch 0.5%/40k interp 3.0%/0k backoff 0.2%/1k halt 0.0%/0k | lifted+dispatch 76.8% | during PPU taskwait 2100 ms | getllar 120k (72% re-polls of an unchanged line)", 0);
            (void)w;
            printf("[LANEPROF] w%d: %lld runs (%lld busy), lane time %.0f ms (busy runs %.0f ms, %.0f us/busy run) |"
                   " %s %.1f%%/%lldk | lifted+dispatch %.1f%% | during PPU taskwait %.0f ms | getllar %lldk (%.0f%% re-polls of an unchanged line) (ab %d)\n",
                   6, 800LL, 500LL, 4100.0, 3900.0, 7800.0, "dma", 20.0, 500LL, 70.0, 800.0, 40LL, 50.0, 0);
        }
        printf("[GPUPROF] last %u frames: GPU %.2f ms/frame (start->end of the frame's command list); top passes:%c", 300u, 4.1, 10);
        printf("[GPUPROF]   %6.2f ms/frame  %5.1f passes/frame  %s%c", 1.5, 1.0, "main color", 10);
    }
    printf("[FRAMEPCT] run t=%.1f: %llu frames, avg %.2f fps, p50 %.1f ms, p99 %.1f ms, 1%% low %.1f fps, 0.1%% low %.1f fps, worst %.1f ms,"
           " >20ms %llu (%.2f%%), >25ms %llu (%.2f%%), >33ms %llu (%.2f%%)%c",
           90.0, 3000ULL, 1000.0 / fms, fms, fms * 1.6, 25.0, 15.0, 80.0, 400ULL, 13.3, 60ULL, 2.0, 10ULL, 0.3, 10);
    printf("[ABFPS] phase %d x 0x%02X: %u world frames, %.2f fps, mean %.2f ms, %u frames > 50 ms\n", 1, 0u, 1500u, 50.0, 20.0, 2u);
    printf("[TELEM]  tid %2d: %5.1f%% in syscalls: sc%d %.0fms/%u (lr %08X)\n", 1, 25.0, 82, 120.0, 30u, 0x1234u);
    printf("[SPURS-TELEM] \"%s\" part %u hosttid %lu: work passes %.0f%%, empty passes %.0f%%, asleep %.0f%%\n", "SPURS0", 1u, 4242ul, 60.0, 30.0, 10.0);
    printf("[SPIKE] t=%.2f %.1f ms -> %s | render: gpu 1.0\n", 55.5, 48.0, "guest");
    printf("[PERF] %.2f fps | tex %.2fs (%.0f%%, %d calls) | vtx %.2fs"
           " (%.0f%%, %.0fk verts, %.0fk converted, %.0fk mt) | render_frame %.2fs (%.0f%%)"
           " | prepass %.2fs (%.0f%%) [srv %.2fs %.0f%% | pso %.2fs %.0f%% %d calls %d MISS %dKB hashed] | guest %.2fs (%.0f%%)"
           " | texup %d new (create %.2fs) %d reup %d cold-reuse %.1fMB%c",
           50.0, 0.01, 2.0, 30, 0.05, 12.0, 2000.0, 300.0, 100.0, 0.2, 50.0, 0.02, 5.0, 0.01, 2.0, 0.0, 0.0, 900, 0, 0,
           0.2, 50.0, 0, 0.0, 0, 0, 0.0, 10);
    printf("[SOMETHING_NEW] a line the parser does not know\n");
    return 0;
}
