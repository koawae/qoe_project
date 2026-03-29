#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <curl/curl.h>

// ─────────────────────────────────────────
//  CONFIG
// ─────────────────────────────────────────
#define SERVER_URL      "http://localhost:8080"
#define LOG_FILE        "../logs/qoe_log.csv"
#define TOTAL_SEGMENTS  5

#define NUM_QUALITIES   5
static const int BITRATES[NUM_QUALITIES]      = { 100000, 200000, 500000, 1500000, 4000000 };
static const char *QUALITY_NAMES[NUM_QUALITIES] = { "144p", "240p", "480p", "720p", "1080p" };
static const int STREAM_IDS[NUM_QUALITIES]    = { 4, 3, 2, 1, 0 };

// ─────────────────────────────────────────
//  QoE WEIGHTS  ← tuned in Phase 4
// ─────────────────────────────────────────
#define ALPHA   1.0   // bitrate reward
#define BETA    2.0   // smoothness penalty
#define THETA   3.0   // buffer stall penalty

// ─────────────────────────────────────────
//  BANDWIDTH SCENARIOS  (Phase 3)
//  Each entry: label, speed cap in bytes/sec
//  500 kbps  → forces 240p
//  1.5 Mbps  → should pick 480p
//  5   Mbps  → should pick 720p
// ─────────────────────────────────────────
typedef struct {
    const char *label;
    long        bps_cap;   // curl MAX_RECV_SPEED_LARGE value (bytes/sec)
} Scenario;

static const Scenario SCENARIOS[] = {
    { "SLOW   (500 kbps)",  62500   },   //  500000 / 8
    { "MEDIUM (1.5 Mbps)",  187500  },   // 1500000 / 8
    { "FAST   (5 Mbps)",    625000  },   // 5000000 / 8
};
#define NUM_SCENARIOS  3

// ─────────────────────────────────────────
//  STRUCTS
// ─────────────────────────────────────────
typedef struct {
    char  *data;
    size_t size;
} MemoryBuffer;

// ─────────────────────────────────────────
//  CURL WRITE CALLBACK
// ─────────────────────────────────────────
static size_t write_callback(void *contents, size_t size, size_t nmemb, void *userp) {
    size_t realsize = size * nmemb;
    MemoryBuffer *mem = (MemoryBuffer *)userp;
    char *ptr = realloc(mem->data, mem->size + realsize + 1);
    if (!ptr) return 0;
    mem->data = ptr;
    memcpy(&(mem->data[mem->size]), contents, realsize);
    mem->size += realsize;
    mem->data[mem->size] = '\0';
    return realsize;
}

// ─────────────────────────────────────────
//  DOWNLOAD ONE SEGMENT
//  Returns measured throughput in bps, or -1 on error.
//  bps_cap: bytes/sec limit (0 = unlimited)
// ─────────────────────────────────────────
double download_segment(CURL *curl, const char *url, double *elapsed_ms_out, long bps_cap) {
    MemoryBuffer buffer = { .data = malloc(1), .size = 0 };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_callback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);

    // ── Simulate bandwidth cap ──────────────
    if (bps_cap > 0)
        curl_easy_setopt(curl, CURLOPT_MAX_RECV_SPEED_LARGE, (curl_off_t)bps_cap);
    else
        curl_easy_setopt(curl, CURLOPT_MAX_RECV_SPEED_LARGE, (curl_off_t)0);

    struct timespec t_start, t_end;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    CURLcode res = curl_easy_perform(curl);

    clock_gettime(CLOCK_MONOTONIC, &t_end);

    double elapsed_ms = (t_end.tv_sec  - t_start.tv_sec)  * 1000.0
                      + (t_end.tv_nsec - t_start.tv_nsec) / 1e6;
    *elapsed_ms_out = elapsed_ms;

    double throughput = -1.0;
    if (res == CURLE_OK && elapsed_ms > 0) {
        throughput = (buffer.size * 8.0) / (elapsed_ms / 1000.0); // bps
    } else if (res != CURLE_OK) {
        fprintf(stderr, "  curl error: %s\n", curl_easy_strerror(res));
    }

    free(buffer.data);
    return throughput;
}

// ─────────────────────────────────────────
//  ABR LOGIC
//  Simple throughput-based: pick highest
//  quality whose bitrate fits in 80% of
//  measured throughput (safety margin).
// ─────────────────────────────────────────
int abr_select_quality(double throughput_bps) {
    double available = throughput_bps * 0.8;
    int best = 0; // default: lowest quality
    for (int i = 0; i < NUM_QUALITIES; i++) {
        if (BITRATES[i] <= available)
            best = i;
    }
    return best;
}

// ─────────────────────────────────────────
//  QoE FORMULA
//  QoE = alpha*norm_bitrate - beta*switch - theta*stall
// ─────────────────────────────────────────
double calculate_qoe(int bitrate, int quality_switch, int buffer_event,
                     double alpha, double beta, double theta) {
    double norm_bitrate = (double)bitrate / 1500000.0; // normalise to max
    return alpha * norm_bitrate
         - beta  * quality_switch
         - theta * buffer_event;
}

// ─────────────────────────────────────────
//  RUN ONE SCENARIO
//  Downloads TOTAL_SEGMENTS with given cap,
//  writes to CSV, returns average QoE.
// ─────────────────────────────────────────
double run_scenario(const Scenario *sc, FILE *log,
                    double alpha, double beta, double theta,
                    int print_header) {
    CURL *curl = curl_easy_init();
    if (!curl) { fprintf(stderr, "curl_easy_init failed\n"); return 0; }

    if (print_header) {
        fprintf(log, "scenario,segment,quality,bitrate_bps,throughput_bps,"
                     "dl_time_ms,quality_switch,buffer_event,qoe\n");
        fflush(log);
    }

    printf("\n┌─────────────────────────────────────────┐\n");
    printf("│  Scenario: %-30s│\n", sc->label);
    printf("│  Weights: α=%.1f  β=%.1f  θ=%.1f               │\n", alpha, beta, theta);
    printf("└─────────────────────────────────────────┘\n");
    printf("%-8s %-8s %-12s %-12s %-10s %-8s\n",
           "Seg", "Quality", "Bitrate", "Throughput", "DL(ms)", "QoE");
    printf("─────────────────────────────────────────────────────\n");

    int    prev_quality  = -1;
    double total_qoe     = 0.0;
    // Seed initial throughput estimate (use middle quality's bitrate)
    double est_throughput = BITRATES[1] * 1.5;

    for (int seg = 1; seg <= TOTAL_SEGMENTS; seg++) {
        // ── Pick quality via ABR ──────────────
        int quality = abr_select_quality(est_throughput);
        int stream_id = STREAM_IDS[quality];

        char url[256];
        snprintf(url, sizeof(url),
                 "%s/chunk-stream%d-%05d.m4s", SERVER_URL, stream_id, seg);

        double elapsed_ms = 0;
        double throughput = download_segment(curl, url, &elapsed_ms, sc->bps_cap);

        // ── Fallback if download failed ───────
        if (throughput < 0) {
            throughput = est_throughput * 0.5; // penalise estimate
        }
        est_throughput = throughput; // update running estimate

        // ── Detect events ─────────────────────
        // Buffer stall: download took longer than 2s per segment
        int buffer_event  = (elapsed_ms > 2000) ? 1 : 0;
        int quality_switch = (prev_quality >= 0 && quality != prev_quality) ? 1 : 0;

        // ── QoE ───────────────────────────────
        double qoe = calculate_qoe(BITRATES[quality], quality_switch,
                                   buffer_event, alpha, beta, theta);
        total_qoe += qoe;

        // ── Log ───────────────────────────────
        fprintf(log, "%s,%d,%s,%d,%.0f,%.1f,%d,%d,%.4f\n",
                sc->label, seg, QUALITY_NAMES[quality],
                BITRATES[quality], throughput, elapsed_ms,
                quality_switch, buffer_event, qoe);
        fflush(log);

        printf("%-8d %-8s %-12d %-12.0f %-10.1f %-8.4f\n",
               seg, QUALITY_NAMES[quality], BITRATES[quality],
               throughput, elapsed_ms, qoe);

        prev_quality = quality;
    }

    double avg_qoe = total_qoe / TOTAL_SEGMENTS;
    printf("─────────────────────────────────────────────────────\n");
    printf("  Average QoE: %.4f\n\n", avg_qoe);

    curl_easy_cleanup(curl);
    return avg_qoe;
}

// ─────────────────────────────────────────
//  PHASE 4 — GRID SEARCH for best α, β, θ
//  Re-reads the CSV and tries combinations.
// ─────────────────────────────────────────
void phase4_grid_search(void) {
    printf("\n╔═════════════════════════════════════════╗\n");
    printf("║        PHASE 4 — Weight Grid Search     ║\n");
    printf("╚═════════════════════════════════════════╝\n");

    // ── Read CSV back ──────────────────────
    FILE *f = fopen(LOG_FILE, "r");
    if (!f) { fprintf(stderr, "Cannot open %s\n", LOG_FILE); return; }

    // Skip header
    char line[512];
    fgets(line, sizeof(line), f);

    // Parse: scenario,segment,quality,bitrate_bps,throughput_bps,
    //        dl_time_ms,quality_switch,buffer_event,qoe
    int    bitrates[NUM_SCENARIOS * TOTAL_SEGMENTS];
    int    switches[NUM_SCENARIOS * TOTAL_SEGMENTS];
    int    stalls  [NUM_SCENARIOS * TOTAL_SEGMENTS];
    int    count = 0;

    while (fgets(line, sizeof(line), f) && count < NUM_SCENARIOS * TOTAL_SEGMENTS) {
        char scen[64], qual[16];
        int  br, qs, be;
        double tput, dlms, qoe;
        if (sscanf(line, "%63[^,],%*d,%15[^,],%d,%lf,%lf,%d,%d,%lf",
                   scen, qual, &br, &tput, &dlms, &qs, &be, &qoe) == 8) {
            bitrates[count] = br;
            switches[count] = qs;
            stalls  [count] = be;
            count++;
        }
    }
    fclose(f);

    if (count == 0) { printf("No data found in CSV.\n"); return; }
    printf("Loaded %d segment records.\n\n", count);

    // ── Grid search ────────────────────────
    double alphas[] = { 0.5, 1.0, 1.5, 2.0 };
    double betas [] = { 0.5, 1.0, 1.5, 2.0, 3.0 };
    double thetas[] = { 0.5, 1.0, 2.0, 3.0, 4.0 };

    double best_avg  = -1e9;
    double best_a = 1.0, best_b = 2.0, best_t = 3.0;

    for (int ai = 0; ai < 4; ai++) {
    for (int bi = 0; bi < 5; bi++) {
    for (int ti = 0; ti < 5; ti++) {
        double a = alphas[ai], b = betas[bi], t = thetas[ti];
        double total = 0;
        for (int i = 0; i < count; i++) {
            total += calculate_qoe(bitrates[i], switches[i], stalls[i], a, b, t);
        }
        double avg = total / count;
        if (avg > best_avg) {
            best_avg = avg;
            best_a = a; best_b = b; best_t = t;
        }
    }}}

    printf("┌─────────────────────────────────────────┐\n");
    printf("│           BEST WEIGHTS FOUND             │\n");
    printf("│                                          │\n");
    printf("│   alpha (bitrate reward)  = %.1f          │\n", best_a);
    printf("│   beta  (switch penalty)  = %.1f          │\n", best_b);
    printf("│   theta (stall  penalty)  = %.1f          │\n", best_t);
    printf("│                                          │\n");
    printf("│   Best avg QoE = %.4f                 │\n", best_avg);
    printf("└─────────────────────────────────────────┘\n");
    printf("\nUpdate ALPHA=%.1f  BETA=%.1f  THETA=%.1f in client.c\n",
           best_a, best_b, best_t);
}

// ─────────────────────────────────────────
//  MAIN
// ─────────────────────────────────────────
int main(void) {
    curl_global_init(CURL_GLOBAL_DEFAULT);

    // Open log (overwrite each full run)
    FILE *log = fopen(LOG_FILE, "w");
    if (!log) { perror("fopen log"); return 1; }

    printf("╔═════════════════════════════════════════╗\n");
    printf("║     QoE ABR Client — Phase 3 & 4        ║\n");
    printf("╚═════════════════════════════════════════╝\n");
    printf("Weights: α=%.1f  β=%.1f  θ=%.1f\n\n", (double)ALPHA, (double)BETA, (double)THETA);

    double scenario_qoe[NUM_SCENARIOS];

    for (int s = 0; s < NUM_SCENARIOS; s++) {
        scenario_qoe[s] = run_scenario(&SCENARIOS[s], log,
                                       ALPHA, BETA, THETA,
                                       s == 0 /* header on first run */);
    }

    fclose(log);
    curl_global_cleanup();

    // ── Summary table ──────────────────────
    printf("╔═════════════════════════════════════════╗\n");
    printf("║            SCENARIO SUMMARY              ║\n");
    printf("╠═════════════════════════════════════════╣\n");
    for (int s = 0; s < NUM_SCENARIOS; s++) {
        printf("║  %-24s  QoE = %6.4f  ║\n",
               SCENARIOS[s].label, scenario_qoe[s]);
    }
    printf("╚═════════════════════════════════════════╝\n");
    printf("Log saved to: %s\n\n", LOG_FILE);

    // ── Phase 4 ────────────────────────────
    phase4_grid_search();

    return 0;
}