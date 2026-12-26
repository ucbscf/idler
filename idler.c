/*
 * idler - Displays the name of (hopefully) idle machine(s)
 *
 * Author: Phil Spector <spector@stat.Berkeley.EDU>
 *
 * Usage: idler [ -nNUMBER -tSECONDS -sN -l -r -h -V ] hostname [ hostnames ... ]
 *
 *  -nNUMBER    Show NUMBER machine with lowest load; default is 1.
 *  -tSECONDS   Set timeout for rpc calls to SECONDS; default is 10.
 *              This is the limit for each host, including the port lookup
 *              but not name resolution.
 *  -sN         Use the Nth value of the load average for sorting.
 *              1 for current; 2 for 5 minute; 3 for 15 minute;
 *              default is 1 for current.
 *  -l          Display the actual load averages; default is to
 *              show only the machine names.
 *  -r          Reverse the sorting to display the highest loaded machines.
 *  -h          Display a help message.
 *  -V          Display the version number.
 *
 * The equivalent long options are --number, --timeout, --sort, --load,
 * --reverse, --help and --version.
 *
 * Hosts are queried in parallel, up to MAXTHREADS at a time.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <getopt.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>
#include <rpc/rpc.h>
#include <rpc/pmap_prot.h>
#include <rpcsvc/rstat.h>

#define VERSION "1.6"
#define MAXTHREADS 64

struct host
{
  const char *name;
  int load[3];			/* scaled by FSCALE */
  const char *error;		/* NULL if the host reported its load */
};

static const char *prog;
static int rev, luse, tout = 10;

static struct host *hosts;
static int nhosts, nexthost;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void
usage (void)
{
  fputs ("Usage: idler [ OPTIONS ] HOSTNAME [ HOSTNAME ... ]\n\
Displays the name of an idle machine\n\
\n\
    -n, --number=NUMBER    Show NUMBER machines with lowest load; default is 1.\n\
    -t, --timeout=SECONDS  Set timeout for rpc calls to SECONDS; default is 10.\n\
    -s, --sort=N           Use the Nth value of the load average for sorting.\n\
                           1 for current; 2 for 5 minute; 3 for 15 minute;\n\
                           default is 1 for current.\n\
    -l, --load             Display the actual load averages; default is to\n\
                           show only the machine names.\n\
    -r, --reverse          Reverse the sorting to display the highest loaded\n\
                           machines.\n\
    -h, --help             Display this help and exit.\n\
    -V, --version          Display the version number and exit.\n\
", stdout);
}

/*
 * Make one UDP call, giving up at the deadline.  Port 0 is never passed to
 * clntudp_create, since its own port lookup has a fixed 60 second timeout.
 */
static enum clnt_stat
udp_call (struct sockaddr_in addr, unsigned short port, rpcprog_t program,
	  rpcvers_t vers, rpcproc_t proc, xdrproc_t xargs, void *args,
	  xdrproc_t xres, void *res, const struct timespec *deadline)
{
  struct timespec now;
  struct timeval left, retry;
  enum clnt_stat stat;
  CLIENT *client;
  int sock = RPC_ANYSOCK;

  clock_gettime (CLOCK_MONOTONIC, &now);
  left.tv_sec = deadline->tv_sec - now.tv_sec;
  left.tv_usec = (deadline->tv_nsec - now.tv_nsec) / 1000;
  if (left.tv_usec < 0)
    {
      left.tv_sec--;
      left.tv_usec += 1000000;
    }
  if (left.tv_sec < 0)
    return RPC_TIMEDOUT;

  /* resend lost packets, several times even with a short timeout */
  retry.tv_sec = tout >= 4 ? 1 : 0;
  retry.tv_usec = tout >= 4 ? 0 : tout * 250000;

  addr.sin_port = htons (port);
  client = clntudp_create (&addr, program, vers, retry, &sock);
  if (client == NULL)
    return rpc_createerr.cf_stat;
  stat = clnt_call (client, proc, xargs, args, xres, res, left);
  clnt_destroy (client);
  return stat;
}

static void
query (struct host *h)
{
  struct addrinfo hints, *ai;
  struct sockaddr_in addr;
  struct timespec deadline;
  struct pmap pm;
  struct statstime st;
  unsigned short port = 0;
  enum clnt_stat stat;
  int i;

  memset (&hints, 0, sizeof (hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_DGRAM;
  if (getaddrinfo (h->name, NULL, &hints, &ai) != 0)
    {
      h->error = "can't find address";
      return;
    }
  memcpy (&addr, ai->ai_addr, sizeof (addr));
  freeaddrinfo (ai);

  clock_gettime (CLOCK_MONOTONIC, &deadline);
  deadline.tv_sec += tout;

  pm.pm_prog = RSTATPROG;
  pm.pm_vers = RSTATVERS_TIME;
  pm.pm_prot = IPPROTO_UDP;
  pm.pm_port = 0;
  stat = udp_call (addr, PMAPPORT, PMAPPROG, PMAPVERS, PMAPPROC_GETPORT,
		   (xdrproc_t) xdr_pmap, &pm, (xdrproc_t) xdr_u_short, &port,
		   &deadline);
  if (stat == RPC_SUCCESS && port == 0)
    stat = RPC_PROGNOTREGISTERED;

  memset (&st, 0, sizeof (st));
  if (stat == RPC_SUCCESS)
    stat = udp_call (addr, port, RSTATPROG, RSTATVERS_TIME, RSTATPROC_STATS,
		     (xdrproc_t) xdr_void, NULL, (xdrproc_t) xdr_statstime,
		     &st, &deadline);

  if (stat != RPC_SUCCESS)
    {
      h->error = clnt_sperrno (stat);
      return;
    }
  for (i = 0; i < 3; i++)
    h->load[i] = st.avenrun[i];
}

/* Query hosts until none are left. */
static void *
worker (void *arg)
{
  int i;

  (void) arg;
  for (;;)
    {
      pthread_mutex_lock (&lock);
      i = nexthost < nhosts ? nexthost++ : -1;
      pthread_mutex_unlock (&lock);
      if (i < 0)
	return NULL;
      query (&hosts[i]);
    }
}

static int
cmphost (const void *a, const void *b)
{
  int x = ((const struct host *) a)->load[luse];
  int y = ((const struct host *) b)->load[luse];
  int c = (x > y) - (x < y);

  return rev ? -c : c;
}

static void
prhost (const struct host *h, int printl)
{
  printf ("%s", h->name);
  if (printl)
    printf ("\t%s%6.2f%6.2f%6.2f", strlen (h->name) < 8 ? "\t" : "",
	    (double) h->load[0] / FSCALE,
	    (double) h->load[1] / FSCALE, (double) h->load[2] / FSCALE);
  printf ("\n");
}

int
main (int argc, char **argv)
{
  static const struct option longopts[] = {
    {"number", required_argument, NULL, 'n'},
    {"timeout", required_argument, NULL, 't'},
    {"sort", required_argument, NULL, 's'},
    {"load", no_argument, NULL, 'l'},
    {"reverse", no_argument, NULL, 'r'},
    {"help", no_argument, NULL, 'h'},
    {"version", no_argument, NULL, 'V'},
    {NULL, 0, NULL, 0}
  };
  pthread_t threads[MAXTHREADS];
  int printl = 0, nlist = 1;
  int c, i, nthreads, nup;

  if ((prog = strrchr (argv[0], '/')) == NULL)
    prog = argv[0];
  else
    prog++;

  /* the leading + stops glibc from looking for options after hostnames */
  while ((c = getopt_long (argc, argv, "+hln:rs:t:V", longopts, NULL)) != -1)
    switch (c)
      {
      case 'l':
	printl = 1;
	break;
      case 'r':
	rev = 1;
	break;
      case 'n':
	nlist = atoi (optarg);
	if (nlist < 1)
	  {
	    fprintf (stderr,
		     "%s: Value for -n should be positive. Option ignored.\n",
		     prog);
	    nlist = 1;
	  }
	break;
      case 's':
	luse = atoi (optarg) - 1;
	if (luse < 0 || luse > 2)
	  {
	    fprintf (stderr,
		     "%s: Value for -s must be either 1, 2, or 3. Option ignored.\n",
		     prog);
	    luse = 0;
	  }
	break;
      case 't':
	tout = atoi (optarg);
	if (tout < 1)
	  {
	    fprintf (stderr,
		     "%s: Value for -t should be positive. Option ignored.\n",
		     prog);
	    tout = 10;
	  }
	break;
      case 'h':
	usage ();
	exit (0);
      case 'V':
	printf ("idler %s\n", VERSION);
	exit (0);
      default:			/* getopt_long has already printed a message */
	break;
      }

  nhosts = argc - optind;
  if (nhosts == 0)
    {
      usage ();
      exit (0);
    }

  if ((hosts = calloc (nhosts, sizeof (*hosts))) == NULL)
    {
      fprintf (stderr, "%s: out of memory\n", prog);
      exit (1);
    }
  for (i = 0; i < nhosts; i++)
    hosts[i].name = argv[optind + i];

  /*
   * The main thread is a worker too, so everything still gets done if
   * threads can't be created.
   */
  for (nthreads = 0; nthreads < MAXTHREADS - 1 && nthreads < nhosts - 1;
       nthreads++)
    if (pthread_create (&threads[nthreads], NULL, worker, NULL) != 0)
      break;
  worker (NULL);
  for (i = 0; i < nthreads; i++)
    pthread_join (threads[i], NULL);

  /* report failures, and move the hosts that answered to the front */
  nup = 0;
  for (i = 0; i < nhosts; i++)
    if (hosts[i].error != NULL)
      fprintf (stderr, "%s: Warning: skipping %s: %s\n", prog,
	       hosts[i].name, hosts[i].error);
    else
      hosts[nup++] = hosts[i];

  if (nup == 0)
    {
      fprintf (stderr, "%s: error: no machines reporting!\n", prog);
      exit (1);
    }

  qsort (hosts, nup, sizeof (*hosts), cmphost);

  if (nlist == 1)
    {				/* choose randomly among ties for first */
      for (i = 1; i < nup && cmphost (&hosts[0], &hosts[i]) == 0; i++)
	;
      srandom ((unsigned) time (NULL) ^ ((unsigned) getpid () << 16));
      prhost (&hosts[random () % i], printl);
    }
  else
    for (i = 0; i < nup && i < nlist; i++)
      prhost (&hosts[i], printl);

  exit (0);
}
