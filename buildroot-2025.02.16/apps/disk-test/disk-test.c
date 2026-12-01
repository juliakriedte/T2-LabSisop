#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EV_QUEUE "block_bio_queue:"
#define EV_ISSUE "block_rq_issue:"
#define NBUCKETS (1 << 16)
#define TOP_N 5

struct req {
    unsigned long long sector;
    char rw;
    double t_queue;     /* instante da chegada (s) */
    double wait;        /* tempo de espera (s) */
    long arr_idx;       /* posição na ordem de chegada (só atendidas) */
    long svc_rank;      /* posição na ordem de atendimento */
    int matched;
    long next;          /* próxima requisição na mesma lista do hash */
};

static struct req *reqs;
static long n_reqs, cap_reqs;
static long head[NBUCKETS], tail[NBUCKETS];

static unsigned hash_key(unsigned long long sector, char rw)
{
    return (unsigned)((sector * 11400714819323198485ull + (unsigned char)rw) >> 48) % NBUCKETS;
}

static long add_req(unsigned long long sector, char rw, double t)
{
    if (n_reqs == cap_reqs) {
        cap_reqs = cap_reqs ? cap_reqs * 2 : 4096;
        reqs = realloc(reqs, cap_reqs * sizeof(*reqs));
        if (reqs == NULL) {
            perror("realloc");
            exit(1);
        }
    }
    long i = n_reqs++;
    reqs[i] = (struct req){ .sector = sector, .rw = rw, .t_queue = t, .next = -1 };

    unsigned h = hash_key(sector, rw);
    if (tail[h] < 0)
        head[h] = i;
    else
        reqs[tail[h]].next = i;
    tail[h] = i;
    return i;
}

/* Chegada mais antiga ainda não atendida com o mesmo setor e operação. */
static long find_req(unsigned long long sector, char rw)
{
    unsigned h = hash_key(sector, rw);

    while (head[h] >= 0 && reqs[head[h]].matched)
        head[h] = reqs[head[h]].next;
    if (head[h] < 0) {
        tail[h] = -1;
        return -1;
    }
    for (long j = head[h]; j >= 0; j = reqs[j].next)
        if (!reqs[j].matched && reqs[j].sector == sector && reqs[j].rw == rw)
            return j;
    return -1;
}

static char parse_rw(const char *s)
{
    const char *e = s;
    char first = *s;

    while (*e && *e != ' ')
        e++;
    for (const char *c = s; c < e; c++) {
        if (*c == 'W')
            return 'W';
        if (*c == 'R')
            return 'R';
    }
    return first;
}

static unsigned long long diff(unsigned long long a, unsigned long long b)
{
    return a > b ? a - b : b - a;
}

int main(int argc, char *argv[])
{
    const char *path = argc > 1 ? argv[1] : "/root/trace.txt";
    const char *dev = argc > 2 ? argv[2] : "8,16";
    size_t devlen = strlen(dev);
    char line[1024];

    unsigned long long dist_arr = 0, dist_svc = 0, last_arr = 0, last_svc = 0;
    long n_arr = 0, n_svc = 0, n_unmatched = 0, n_svc_matched = 0;
    long expired = 0, disp_full = 0, disp_timer = 0;

    for (int i = 0; i < NBUCKETS; i++)
        head[i] = tail[i] = -1;

    FILE *f = fopen(path, "r");
    if (f == NULL) {
        perror(path);
        return 1;
    }

    while (fgets(line, sizeof(line), f)) {
        /* mensagens do trace_printk do módulo */
        if (strstr(line, "sstf: prazo expirado") != NULL)
            expired++;
        else if (strstr(line, "sstf: inicio de despacho")) {
            if (strstr(line, "motivo=fila_cheia"))
                disp_full++;
            else if (strstr(line, "motivo=tempo_esgotado"))
                disp_timer++;
        }

        int is_queue = 1;
        char *ev = strstr(line, EV_QUEUE);
        if (ev == NULL) {
            ev = strstr(line, EV_ISSUE);
            is_queue = 0;
        }
        if (ev == NULL)
            continue;

        /* dispositivo logo após o nome do evento */
        char *q = ev + strlen(is_queue ? EV_QUEUE : EV_ISSUE);
        while (*q == ' ')
            q++;
        if (strncmp(q, dev, devlen) != 0 || q[devlen] != ' ')
            continue;
        q += devlen + 1;
        char rw = parse_rw(q);

        /* timestamp: token "segundos.micros:" imediatamente antes do evento */
        double t = 0;
        char *ts = ev - 2;
        if (ts > line && *ts == ':') {
            while (ts > line && ts[-1] != ' ')
                ts--;
            t = strtod(ts, NULL);
        }

        /* setor inicial: número antes do " + " */
        char *p = strstr(q, " + ");
        if (p == NULL)
            continue;
        while (p > q && p[-1] != ' ')
            p--;
        unsigned long long sector = strtoull(p, NULL, 10);

        if (is_queue) {
            if (n_arr++ > 0)
                dist_arr += diff(sector, last_arr);
            last_arr = sector;
            add_req(sector, rw, t);
        } else {
            if (n_svc++ > 0)
                dist_svc += diff(sector, last_svc);
            last_svc = sector;

            long j = find_req(sector, rw);
            if (j < 0) {
                n_unmatched++;
                continue;
            }
            reqs[j].matched = 1;
            reqs[j].wait = t - reqs[j].t_queue;
            reqs[j].svc_rank = n_svc_matched++;
        }
    }
    fclose(f);

    /* posição na chegada considerando apenas as requisições atendidas */
    long rank = 0;
    for (long i = 0; i < n_reqs; i++)
        if (reqs[i].matched)
            reqs[i].arr_idx = rank++;

    double sum_wait = 0, max_wait = 0;
    long max_disp = 0, max_disp_req = -1;
    long max_wait_req = -1;
    for (long i = 0; i < n_reqs; i++) {
        if (!reqs[i].matched)
            continue;
        sum_wait += reqs[i].wait;
        if (max_wait_req < 0 || reqs[i].wait > max_wait) {
            max_wait = reqs[i].wait;
            max_wait_req = i;
        }
        long d = reqs[i].svc_rank - reqs[i].arr_idx;
        if (max_disp_req < 0 || d > max_disp) {
            max_disp = d;
            max_disp_req = i;
        }
    }

    printf("Arquivo: %s (dispositivo %s)\n\n", path, dev);
    printf("== Setores percorridos ==\n");
    printf("Chegada (FCFS) %6ld requisições, %12llu setores percorridos\n", n_arr, dist_arr);
    printf("Atendimento    %6ld requisições, %12llu setores percorridos\n", n_svc, dist_svc);
    if (dist_arr > 0)
        printf("Redução:       %.1f%%\n", 100.0 * (1.0 - (double)dist_svc / dist_arr));

    printf("\n== Tempo de espera (atendimento - chegada) ==\n");
    if (n_svc_matched > 0) {
        printf("Requisições casadas: %ld\n", n_svc_matched);
        printf("Espera média:  %.3f ms\n", 1000.0 * sum_wait / n_svc_matched);
        printf("Espera máxima: %.3f ms (setor %llu)\n", 1000.0 * max_wait, reqs[max_wait_req].sector);
    } else {
        printf("Nenhuma requisição casada entre chegada e atendimento\n");
    }
    if (n_unmatched > 0)
        printf("Aviso: %ld atendimento(s) sem chegada correspondente\n", n_unmatched);
    if (n_arr != n_svc || n_svc_matched != n_arr)
        printf("Aviso: chegadas (%ld), atendimentos (%ld) e casadas (%ld) diferem; "
               "confira o rastreamento\n", n_arr, n_svc, n_svc_matched);

    printf("\n== Deslocamento ==\n");
    if (max_disp_req >= 0)
        printf("Deslocamento máximo: %ld posições (setor %llu)\n", max_disp, reqs[max_disp_req].sector);

    printf("\n== Despachos (trace_printk) ==\n");
    printf("Início por fila cheia:      %ld\n", disp_full);
    printf("Início por fim de espera:   %ld\n", disp_timer);
    printf("Despachos por prazo expirado: %ld\n", expired);

    if (n_svc_matched > 0) {
        printf("\n== Requisições mais prejudicadas (maiores esperas) ==\n");
        printf("%-12s %-4s %-12s %-14s\n", "setor", "op", "espera (ms)", "deslocamento");
        for (int k = 0; k < TOP_N; k++) {
            long best = -1;
            for (long i = 0; i < n_reqs; i++)
                if (reqs[i].matched && reqs[i].wait >= 0 && (best < 0 || reqs[i].wait > reqs[best].wait))
                    best = i;
            if (best < 0)
                break;
            printf("%-12llu %-4c %-12.3f %-14ld\n", reqs[best].sector, reqs[best].rw,
                   1000.0 * reqs[best].wait, reqs[best].svc_rank - reqs[best].arr_idx);
            reqs[best].wait = -1;   /* já listada */
        }
    }

    free(reqs);
    return 0;
}