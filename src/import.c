/* shakti/src/import.c — .ie module loader */
#include "shakti_internal.h"
#include <sys/stat.h>

/* fopen() may succeed on directories (Linux); reject non-regular files. */
FILE *fopen_regular(const char *path, char *err, size_t err_cap) {
    struct stat sb;
    FILE *f;
    if (!path || !path[0]) return NULL;
    if (stat(path, &sb) != 0) return NULL;
    if (!S_ISREG(sb.st_mode)) {
        if (err && err_cap)
            snprintf(err, err_cap, "not a regular file: %s", path);
        return NULL;
    }
    f = fopen(path, "r");
    return f;
}
/* Every run of a module is an environment that holds the module's functions, and each of those
 * functions holds the environment (its closure), so reference counts alone never free a run, not
 * even once nothing else refers to it: its functions kept their slots in the function table for
 * good. import keeps one reference to each run and, after each import, frees the runs nothing
 * outside the runs refers to. It counts the references the runs, and the lists, dicts and
 * functions they hold, hold to one another (trial deletion, as cycle collectors do): whatever has
 * more references than those is in use from outside, and so is all it holds; a run that is not is
 * unreachable, and emptying it frees it and its functions. */
static Env **mod_runs;
static int mod_runs_n, mod_runs_cap;
typedef struct { void *p; int64_t refs; int env, live; } RunNode;
typedef struct { RunNode *n; int len, cap, *slot, nslot, *stack, top; } RunGraph;
static uint32_t run_hash(const void *p) { uintptr_t u = (uintptr_t)p; return (uint32_t)((u >> 4) ^ (u >> 20)); }
static int run_find(RunGraph *g, const void *p) {
    for (uint32_t h = run_hash(p) & (uint32_t)(g->nslot - 1); g->slot[h]; h = (h + 1) & (uint32_t)(g->nslot - 1))
        if (g->n[g->slot[h] - 1].p == p) return g->slot[h] - 1;
    return -1;
}
static int run_add(RunGraph *g, void *p, int env, int64_t refs) {
    if (2 * (g->len + 1) > g->nslot) {
        g->nslot = g->nslot ? 2 * g->nslot : 64;
        free(g->slot);
        g->slot = x_calloc((size_t)g->nslot, sizeof(int), "import");
        for (int i = 0; i < g->len; i++) {
            uint32_t h = run_hash(g->n[i].p) & (uint32_t)(g->nslot - 1);
            while (g->slot[h]) h = (h + 1) & (uint32_t)(g->nslot - 1);
            g->slot[h] = i + 1;
        }
    }
    if (g->len == g->cap) {
        g->cap = g->cap ? 2 * g->cap : 64;
        g->n = x_realloc(g->n, (size_t)g->cap * sizeof(RunNode), "import");
        g->stack = x_realloc(g->stack, (size_t)g->cap * sizeof(int), "import");
    }
    uint32_t h = run_hash(p) & (uint32_t)(g->nslot - 1);
    while (g->slot[h]) h = (h + 1) & (uint32_t)(g->nslot - 1);
    g->slot[h] = g->len + 1;
    g->n[g->len] = (RunNode){ p, refs, env, 0 };
    return g->len++;
}
/* One reference: counted off its target, or (mark) making it live. env is 1 for an environment's
 * parent, which is followed only to a run (the parent of a run is the importer's environment, whose
 * values the walk would otherwise visit at every import), and 2 for a function's closure (a run, or
 * the call that made the function); values that hold no references are left out. */
static void run_ref(RunGraph *g, void *p, int env, int mark) {
    V *v = p;
    if (!p || (!env && !(v->t == T_LIST || v->t == T_DICT || v->t == T_TABLE || (v->t == T_FN && v->n != -1))))
        return;
    int j = run_find(g, p);
    if (j < 0) {
        if (env == 1) return;
        j = run_add(g, p, env != 0, env ? ((Env *)p)->rc : v->rc);
    }
    if (!mark) g->n[j].refs--;
    else if (!g->n[j].live) { g->n[j].live = 1; g->stack[g->top++] = j; }
}
/* The references node i holds: what v_free and env_free let go of. */
static void run_refs(RunGraph *g, int i, int mark) {
    if (g->n[i].env) {
        Env *e = g->n[i].p;
        for (int k = 0; k < e->len; k++) run_ref(g, e->vals[k], 0, mark);
        run_ref(g, e->parent, 1, mark);
        return;
    }
    V *v = g->n[i].p;
    switch (v->t) {
    case T_LIST: for (int64_t k = 0; k < v->n; k++) run_ref(g, v->L[k], 0, mark); break;
    case T_DICT: case T_TABLE: run_ref(g, v->keys, 0, mark); run_ref(g, v->vals, 0, mark); break;
    case T_FN:
        run_ref(g, v->params, 0, mark);
        run_ref(g, v->defaults, 0, mark);
        run_ref(g, v->closure, 2, mark);
        break;
    default: break;
    }
}
static void keep_run(Env *e) {
    if (mod_runs_n == mod_runs_cap) {
        mod_runs_cap = mod_runs_cap ? 2 * mod_runs_cap : 16;
        mod_runs = x_realloc(mod_runs, (size_t)mod_runs_cap * sizeof(Env *), "import");
    }
    env_ref(e);
    mod_runs[mod_runs_n++] = e;
}
static void free_unreachable_runs(void) {
    RunGraph g = {0};
    for (int i = 0; i < mod_runs_n; i++) run_add(&g, mod_runs[i], 1, mod_runs[i]->rc - 1);
    for (int i = 0; i < g.len; i++) run_refs(&g, i, 0);
    for (int i = 0; i < g.len; i++) {
        if (g.n[i].refs <= 0 || g.n[i].live) continue;
        g.n[i].live = 1;
        g.stack[g.top++] = i;
        while (g.top) run_refs(&g, g.stack[--g.top], 1);
    }
    /* empty each unreachable environment (a run, or a call whose function it holds), holding it
     * meanwhile, then let go of it, and of the runs' references */
    for (int i = 0; i < g.len; i++)
        if (g.n[i].env && !g.n[i].live) env_ref(g.n[i].p);
    for (int i = 0; i < g.len; i++) {
        Env *r = g.n[i].p;
        if (!g.n[i].env || g.n[i].live) continue;
        for (int k = 0; k < r->len; k++) { free(r->names[k]); v_free(r->vals[k]); }
        r->len = 0;
    }
    int kept = 0;
    for (int i = 0; i < g.len; i++) {
        if (!g.n[i].env) continue;
        if (g.n[i].live) { if (i < mod_runs_n) mod_runs[kept++] = g.n[i].p; continue; }
        if (i < mod_runs_n) env_free(g.n[i].p);
        env_free(g.n[i].p);
    }
    mod_runs_n = kept;
    free(g.n); free(g.slot); free(g.stack);
}
static const char *SHAKTI_SQL_FLAG = "__shakti_sql__";
static int is_sql_import(const char *name) {
    P(!name || !name[0],0)
    if (!strcmp(name, "sql")) return 1;
    const char *dot = strrchr(name, '.');
    return dot && !strcmp(dot + 1, "sql");
}
static int shakti_sql_enabled(Env *e) {
    V *v = env_get(e, SHAKTI_SQL_FLAG);
    return v && v->t == T_BOOL && v->j;
}
V *require_sql(Env *e) {
    P(!shakti_sql_enabled(e),v_err("SQL requires: import sql"))
    return NULL;
}
static int import_name_safe(const char *name) {
    const char *p;
    if (!name || !name[0]) return 0;
    if (name[0] == '/' || name[0] == '\\') return 0;
    if (strstr(name, "..")) return 0;
    for (p = name; *p; p++)
        if (*p == '/' || *p == '\\') return 0;
    return 1;
}
V *do_import(const char *name, Env *e) {
    P(!name || !name[0],v_err("import requires a module name"))
    if (!import_name_safe(name))
        return v_err("import: module name must be a relative identifier");
    {
        const char *dot = strchr(name, '.');
        if (dot && (dot - name) >= 256)
            return v_err("import: parent name too long");
    }
    char path[8192];
    char open_err[256];
    FILE *f = NULL;
    open_err[0] = 0;
    /* Prefer .ie before extensionless paths so import name does not open a
     * same-named binary. */
    if(g_lib_path[0]) { snprintf(path,sizeof(path),"%s/%s.ie",g_lib_path,name); f=fopen_regular(path, open_err, sizeof open_err); }
    if(!f) {
        const char *env = getenv("SHAKTI_LIB");
        if(env) { snprintf(path,sizeof(path),"%s/%s.ie",env,name); f=fopen_regular(path, open_err, sizeof open_err); }
    }
    if(!f) { snprintf(path,sizeof(path),"%s.ie",name); f=fopen_regular(path, open_err, sizeof open_err); }
    if(!f && g_script_dir[0]) { snprintf(path,sizeof(path),"%s/%s.ie",g_script_dir,name); f=fopen_regular(path, open_err, sizeof open_err); }
    if(!f) {
        char dotpath[8192];
        const char *envlib;
        strncpy(dotpath, name, sizeof(dotpath)-1);
        dotpath[sizeof(dotpath)-1] = 0;
        for(char *p=dotpath; *p; p++) if(*p=='.') *p='/';
        if(g_lib_path[0]) { snprintf(path,sizeof(path),"%s/%s.ie",g_lib_path,dotpath); f=fopen_regular(path, open_err, sizeof open_err); }
        if(!f) {
            envlib = getenv("SHAKTI_LIB");
            if(envlib && envlib[0]) {
                snprintf(path,sizeof(path),"%s/%s.ie",envlib,dotpath); f=fopen_regular(path, open_err, sizeof open_err);
            }
        }
        if(!f) { snprintf(path,sizeof(path),"%s.ie",dotpath); f=fopen_regular(path, open_err, sizeof open_err); }
        if(!f && g_script_dir[0]) {
            snprintf(path,sizeof(path),"%s/%s.ie",g_script_dir,dotpath); f=fopen_regular(path, open_err, sizeof open_err);
        }
    }
    if(!f) f = fopen_regular(name, open_err, sizeof open_err);
    if(!f && g_script_dir[0]) { snprintf(path,sizeof(path),"%s/%s",g_script_dir,name); f=fopen_regular(path, open_err, sizeof open_err); }
    if(!f && g_lib_path[0]) { snprintf(path,sizeof(path),"%s/%s",g_lib_path,name); f=fopen_regular(path, open_err, sizeof open_err); }
    if(!f) {
        const char *env = getenv("SHAKTI_LIB");
        if(env) {
            snprintf(path,sizeof(path),"%s/%s",env,name); f=fopen_regular(path, open_err, sizeof open_err);
        }
    }
    P(!f,v_errf("cannot import '%s'", name))
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if(sz < 0 || sz > 64 * 1024 * 1024) { fclose(f); return v_errf("cannot import '%s': invalid file size", name); }
    char *buf = malloc((size_t)sz+2);
    if(!buf) { fclose(f); return v_err("import: oom"); }
    size_t got = fread(buf, 1, (size_t)sz, f);
    buf[got]='\n'; buf[got+1]=0;
    fclose(f);
    Env *mod_env = env_new(e);
    Node *prog = parse(buf);
    V *r = eval(prog, mod_env);
    {
        int stray = g_breaking || g_continuing || g_returning;
        shakti_clear_flow();
        v_free(r);
        keep_run(mod_env);
        if (stray) {
            node_free(prog);
            free(buf);
            env_free(mod_env);
            return v_err("import: break or return at module top level");
        }
    }
    node_free(prog);
    free(buf);
    V *mk = v_list(mod_env->len), *mv = v_list(mod_env->len);
    i(mod_env->len,{
        mk->L[i] = v_str(mod_env->names[i]);
        mv->L[i] = v_ref(mod_env->vals[i]);
    })
    V *mod_dict = v_dict(mk, mv);
    v_free(mk); v_free(mv);
    char *dot = strchr(name, '.');
    if(dot) {
        char parent[256];
        int plen = dot - name;
        if (plen < 0 || (size_t)plen >= sizeof parent) {
            v_free(mod_dict);
            env_free(mod_env);
            return v_err("import: parent name too long");
        }
        memcpy(parent, name, (size_t)plen); parent[plen] = 0;
        const char *child = dot + 1;
        V *existing = env_get(e, parent);
        if(existing && existing->t == T_DICT) {
            v_dict_set(existing, child, mod_dict);
        } else {
            V *nk = v_list(1), *nv = v_list(1);
            nk->L[0] = v_str(child);
            nv->L[0] = v_ref(mod_dict);
            V *ns = v_dict(nk, nv);
            env_set_kind(e, parent, ns, ENV_BIND_IMPORT);
            v_free(nk); v_free(nv); v_free(ns);
        }
    } else {
        env_set_kind(e, name, mod_dict, ENV_BIND_IMPORT);
    }
    if (is_sql_import(name)) {
        V *flag = v_bool(1);
        env_set_kind(e, SHAKTI_SQL_FLAG, flag, ENV_BIND_INTERNAL);
        v_free(flag);
    }
    v_free(mod_dict);
    env_free(mod_env);
    free_unreachable_runs();
    return v_nil();
}
