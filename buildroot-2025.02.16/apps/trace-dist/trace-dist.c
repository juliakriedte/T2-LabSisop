#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

#define NBUCKETS 65536
#define TOP_N 10

struct event {
	long long sector;
	int dir;
	double time;
	long index;
};

struct pending {
	long long sector;
	int dir;
	double time;
	long index;
	struct pending *next;
};

static struct event *arrivals;
static long n_arrivals, cap_arrivals;
static struct event *issues;
static long n_issues, cap_issues;
static struct pending *buckets[NBUCKETS];

static long motivo_fila_cheia, motivo_tempo_esgotado, prazo_expirado;

struct harmed {
	long long sector;
	double wait;
	long deslocamento;
};
static struct harmed top[TOP_N];
static int n_top;

static void push_event(struct event **list, long *n, long *cap, long long sector, int dir, double time)
{
	if (*n == *cap) {
		*cap = *cap ? *cap * 2 : 1024;
		*list = realloc(*list, *cap * sizeof(**list));
	}
	(*list)[*n].sector = sector;
	(*list)[*n].dir = dir;
	(*list)[*n].time = time;
	(*list)[*n].index = *n;
	(*n)++;
}

static unsigned long hash_key(long long sector, int dir)
{
	return ((unsigned long)(sector * 2 + dir)) % NBUCKETS;
}

static void pending_add(long long sector, int dir, double time, long index)
{
	unsigned long h = hash_key(sector, dir);
	struct pending *p = malloc(sizeof(*p));

	p->sector = sector;
	p->dir = dir;
	p->time = time;
	p->index = index;
	p->next = NULL;

	if (!buckets[h]) {
		buckets[h] = p;
	} else {
		struct pending *last = buckets[h];

		while (last->next)
			last = last->next;
		last->next = p;
	}
}

static int pending_take(long long sector, int dir, double *time, long *index)
{
	unsigned long h = hash_key(sector, dir);
	struct pending *prev = NULL, *p = buckets[h];

	while (p) {
		if (p->sector == sector && p->dir == dir) {
			*time = p->time;
			*index = p->index;
			if (prev)
				prev->next = p->next;
			else
				buckets[h] = p->next;
			free(p);
			return 1;
		}
		prev = p;
		p = p->next;
	}
	return 0;
}

static double atof_range(const char *start, const char *end)
{
	char buf[64];
	long len = end - start;

	if (len <= 0 || len >= (long)sizeof(buf))
		return 0.0;
	memcpy(buf, start, len);
	buf[len] = '\0';
	return atof(buf);
}

static double parse_timestamp(const char *line, const char *event_pos)
{
	const char *p = event_pos;
	const char *end;

	while (p > line && isspace((unsigned char)*(p - 1)))
		p--;
	if (p > line && *(p - 1) == ':')
		p--;

	end = p;
	while (p > line && (isdigit((unsigned char)*(p - 1)) || *(p - 1) == '.'))
		p--;

	return atof_range(p, end);
}

#define TARGET_DEVICE "8,16"

static int parse_event_line(const char *line, const char *tag, long long *sector, int *dir, double *time)
{
	const char *pos = strstr(line, tag);
	const char *rest, *plus, *num_start, *dev_start;
	char dirch;
	size_t dev_len = strlen(TARGET_DEVICE);

	if (!pos)
		return 0;

	rest = pos + strlen(tag);
	while (*rest == ' ' || *rest == '\t')
		rest++;

	dev_start = rest;
	while (*rest && *rest != ' ' && *rest != '\t')
		rest++;
	if ((size_t)(rest - dev_start) != dev_len || strncmp(dev_start, TARGET_DEVICE, dev_len) != 0)
		return 0;

	*time = parse_timestamp(line, pos);

	while (*rest == ' ' || *rest == '\t')
		rest++;

	dirch = *rest;
	*dir = (dirch == 'W' || dirch == 'w') ? 1 : 0;

	plus = strstr(rest, " + ");
	if (!plus)
		return 0;

	num_start = plus;
	while (num_start > rest && !isspace((unsigned char)*(num_start - 1)))
		num_start--;

	*sector = atoll(num_start);

	return 1;
}

static void record_harmed(long long sector, double wait, long deslocamento)
{
	int i, pos;

	if (n_top < TOP_N) {
		pos = n_top++;
	} else if (wait > top[TOP_N - 1].wait) {
		pos = TOP_N - 1;
	} else {
		return;
	}

	top[pos].sector = sector;
	top[pos].wait = wait;
	top[pos].deslocamento = deslocamento;

	for (i = pos; i > 0 && top[i].wait > top[i - 1].wait; i--) {
		struct harmed tmp = top[i];

		top[i] = top[i - 1];
		top[i - 1] = tmp;
	}
}

int main(int argc, char *argv[])
{
	const char *path = argc > 1 ? argv[1] : "/root/trace.txt";
	char line[1024];
	FILE *f;

	f = fopen(path, "r");
	if (!f) {
		perror(path);
		return 1;
	}

	while (fgets(line, sizeof(line), f)) {
		long long sector;
		int dir;
		double time;

		if (parse_event_line(line, "block_bio_queue:", &sector, &dir, &time))
			push_event(&arrivals, &n_arrivals, &cap_arrivals, sector, dir, time);

		if (parse_event_line(line, "block_rq_issue:", &sector, &dir, &time))
			push_event(&issues, &n_issues, &cap_issues, sector, dir, time);

		if (strstr(line, "sstf:")) {
			if (strstr(line, "prazo expirado"))
				prazo_expirado++;
			else if (strstr(line, "motivo=fila_cheia"))
				motivo_fila_cheia++;
			else if (strstr(line, "motivo=tempo_esgotado"))
				motivo_tempo_esgotado++;
		}
	}
	fclose(f);

	long long fcfs_total = 0, issue_total = 0, head;

	head = 0;
	for (long i = 0; i < n_arrivals; i++) {
		fcfs_total += llabs(arrivals[i].sector - head);
		head = arrivals[i].sector;
	}

	head = 0;
	for (long i = 0; i < n_issues; i++) {
		issue_total += llabs(issues[i].sector - head);
		head = issues[i].sector;
	}

	for (long i = 0; i < n_arrivals; i++)
		pending_add(arrivals[i].sector, arrivals[i].dir, arrivals[i].time, arrivals[i].index);

	double wait_sum = 0, wait_max = 0;
	long deslocamento_max = 0;
	long matched = 0;

	for (long j = 0; j < n_issues; j++) {
		double arr_time;
		long arr_index;

		if (!pending_take(issues[j].sector, issues[j].dir, &arr_time, &arr_index))
			continue;

		double wait_ms = (issues[j].time - arr_time) * 1000.0;
		long deslocamento = j - arr_index;

		wait_sum += wait_ms;
		if (wait_ms > wait_max)
			wait_max = wait_ms;
		if (deslocamento > deslocamento_max)
			deslocamento_max = deslocamento;
		matched++;

		record_harmed(issues[j].sector, wait_ms, deslocamento);
	}

	double reducao = fcfs_total ? 100.0 * (fcfs_total - issue_total) / (double)fcfs_total : 0.0;
	double wait_avg = matched ? wait_sum / matched : 0.0;

	printf("Requisicoes (chegada):          %ld\n", n_arrivals);
	printf("Requisicoes (atendimento):      %ld\n", n_issues);
	printf("Requisicoes casadas:            %ld\n", matched);
	printf("\n");
	printf("Setores percorridos (chegada / FCFS): %lld\n", fcfs_total);
	printf("Setores percorridos (atendimento):    %lld\n", issue_total);
	printf("Reducao:                              %.1f%%\n", reducao);
	printf("\n");
	printf("Tempo de espera medio: %.3f ms\n", wait_avg);
	printf("Tempo de espera maximo: %.3f ms\n", wait_max);
	printf("\n");
	printf("Deslocamento maximo: %ld\n", deslocamento_max);
	printf("\n");
	printf("Despachos por prazo expirado: %ld\n", prazo_expirado);
	printf("Inicios de despacho por fila cheia: %ld\n", motivo_fila_cheia);
	printf("Inicios de despacho por fim de espera: %ld\n", motivo_tempo_esgotado);

	if (n_top > 0) {
		printf("\nRequisicoes mais prejudicadas (por tempo de espera):\n");
		printf("%12s %14s %14s\n", "setor", "espera_ms", "deslocamento");
		for (int i = 0; i < n_top; i++)
			printf("%12lld %14.3f %14ld\n", top[i].sector, top[i].wait, top[i].deslocamento);
	}

	return 0;
}
