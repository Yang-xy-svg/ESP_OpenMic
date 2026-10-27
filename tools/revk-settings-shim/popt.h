/* Minimal popt replacement - just enough API for revk_settings.c */
#ifndef POPT_SHIM_H
#define POPT_SHIM_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* getpid() below builds the temporary file name. It lives in <process.h> on
   MinGW and <unistd.h> on POSIX, so include the right one rather than relying
   on an implicit declaration. */
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif

/* open_memstream() - POSIX, missing on MinGW. Backed by a tmpfile, contents
   copied to a malloc'd buffer on fclose. fclose is macro-redirected so we can
   intercept; must therefore be included after <stdio.h> only. */
struct shim_memstream_s
{
   FILE *fp;
   char *name;
   char **ptr;
   size_t *sizeloc;
   struct shim_memstream_s *next;
};
static struct shim_memstream_s *shim_memstreams = NULL;
static int shim_memstream_seq = 0;

static FILE *
shim_open_memstream (char **ptr, size_t *sizeloc)
{
   /* tmpfile() on Windows tries to create in drive root - use TEMP dir instead */
   char name[300];
   const char *tmp = getenv ("TEMP");
   if (!tmp)
      tmp = getenv ("TMP");
   if (!tmp)
      tmp = ".";
   snprintf (name, sizeof (name), "%s\\shim_ms_%d_%d.tmp", tmp, (int) getpid (), shim_memstream_seq++);
   FILE *fp = fopen (name, "w+b");
   if (!fp)
      return NULL;
   struct shim_memstream_s *m = calloc (1, sizeof (*m));
   m->fp = fp;
   m->name = strdup (name);
   m->ptr = ptr;
   m->sizeloc = sizeloc;
   m->next = shim_memstreams;
   shim_memstreams = m;
   return fp;
}

static int
shim_fclose (FILE *fp)
{
   struct shim_memstream_s **pp = &shim_memstreams;
   while (*pp)
   {
      if ((*pp)->fp == fp)
      {
         struct shim_memstream_s *m = *pp;
         fflush (fp);
         long size = ftell (fp);
         if (size < 0)
            size = 0;
         char *buf = malloc (size + 1);
         rewind (fp);
         size_t got = fread (buf, 1, size, fp);
         buf[got] = 0;
         *m->ptr = buf;
         *m->sizeloc = got;
         *pp = m->next;
         fclose (m->fp);
         remove (m->name);
         free (m->name);
         free (m);
         return 0;
      }
      pp = &(*pp)->next;
   }
   return fclose (fp);
}

#define open_memstream shim_open_memstream
#define fclose shim_fclose

#define POPT_ARG_NONE           0
#define POPT_ARG_STRING         1
#define POPT_ARG_INT            2
#define POPT_ARGFLAG_SHOW_DEFAULT 0x00010000
#define POPT_BADOPTION_NOALIAS  0
#define POPT_AUTOHELP           /* help entries not needed */

struct poptOption
{
   const char *longName;
   char shortName;
   unsigned int argInfo;
   void *arg;
   int val;
   const char *descrip;
   const char *argDescrip;
};

typedef struct poptContext_s *poptContext;

struct poptContext_s
{
   int argc;
   const char **argv;
   const struct poptOption *options;
   int next;                    // next argv index to look at
   int noptions;                // remaining non-option args start scanning here
   const char *badOption;
   const char **positional;     // collected non-option args
   int npos, maxpos;
   const char *otherHelp;
};

static poptContext
poptGetContext (const char *name, int argc, const char **argv, const struct poptOption *options, unsigned flags)
{
   (void) name;
   (void) flags;
   poptContext con = calloc (1, sizeof (*con));
   con->argc = argc;
   con->argv = argv;
   con->options = options;
   con->next = 1;
   con->maxpos = argc;
   con->positional = calloc (argc, sizeof (char *));
   return con;
}

static void
poptSetOtherOptionHelp (poptContext con, const char *help)
{
   con->otherHelp = help;
}

static const struct poptOption *
find_long (poptContext con, const char *name, size_t len)
{
   for (const struct poptOption *o = con->options; o->longName || o->shortName; o++)
      if (strlen (o->longName ? : "") == len && !strncmp (o->longName, name, len))
         return o;
   return NULL;
}

static const struct poptOption *
find_short (poptContext con, char c)
{
   for (const struct poptOption *o = con->options; o->longName || o->shortName; o++)
      if (o->shortName == c)
         return o;
   return NULL;
}

static void
set_value (const struct poptOption *o, const char *val)
{
   if (!o->arg)
      return;
   unsigned type = o->argInfo & 0x0F;  // low bits are the arg type
   if (type == POPT_ARG_STRING)
      *(const char **) o->arg = val;
   else if (type == POPT_ARG_INT)
      *(int *) o->arg = atoi (val);
   else if (type == POPT_ARG_NONE)
      *(int *) o->arg = 1;
}

/* Process all remaining args in one go (the tool only calls this once) */
static int
poptGetNextOpt (poptContext con)
{
   while (con->next < con->argc)
   {
      const char *a = con->argv[con->next++];
      if (!strcmp (a, "--"))
      {                         // rest are positional
         while (con->next < con->argc)
            con->positional[con->npos++] = con->argv[con->next++];
         break;
      }
      if (a[0] == '-' && a[1] == '-' && a[2])
      {                         // --long or --long=value
         const char *eq = strchr (a + 2, '=');
         size_t len = eq ? (size_t) (eq - (a + 2)) : strlen (a + 2);
         const struct poptOption *o = find_long (con, a + 2, len);
         if (!o)
         {
            con->badOption = a;
            return -2;
         }
         if (o->argInfo == POPT_ARG_NONE)
            set_value (o, NULL);
         else if (eq)
            set_value (o, eq + 1);
         else if (con->next < con->argc)
            set_value (o, con->argv[con->next++]);
         else
         {
            con->badOption = a;
            return -2;
         }
         continue;
      }
      if (a[0] == '-' && a[1])
      {                         // -x [value] or -xvalue
         const struct poptOption *o = find_short (con, a[1]);
         if (!o)
         {
            con->badOption = a;
            return -2;
         }
         if (o->argInfo == POPT_ARG_NONE)
            set_value (o, NULL);
         else if (a[2])
            set_value (o, a + 2);
         else if (con->next < con->argc)
            set_value (o, con->argv[con->next++]);
         else
         {
            con->badOption = a;
            return -2;
         }
         continue;
      }
      con->positional[con->npos++] = a;
   }
   return -1;
}

static const char *
poptBadOption (poptContext con, unsigned flags)
{
   (void) flags;
   return con->badOption ? : "?";
}

static const char *
poptStrerror (int code)
{
   switch (code)
   {
   case -2:
      return "bad argument";
   default:
      return "error";
   }
}

static const char *
poptPeekArg (poptContext con)
{
   return con->noptions < con->npos ? con->positional[con->noptions] : NULL;
}

static const char *
poptGetArg (poptContext con)
{
   return con->noptions < con->npos ? con->positional[con->noptions++] : NULL;
}

static void
poptPrintUsage (poptContext con, FILE *fp, unsigned flags)
{
   (void) flags;
   fprintf (fp, "Usage: [options] %s\n", con->otherHelp ? : "Arguments");
   for (const struct poptOption *o = con->options; o->longName || o->shortName; o++)
      fprintf (fp, "  %s%s%s\n", o->shortName ? "  -X " : "      ",
               o->longName ? o->longName : "", o->descrip ? o->descrip : "");
}

static void
poptFreeContext (poptContext con)
{
   free ((void *) con->positional);
   free (con);
}

#endif
