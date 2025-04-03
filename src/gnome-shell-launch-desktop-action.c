#include <gio/gio.h>
#include <gio/gdesktopappinfo.h>

G_DECLARE_FINAL_TYPE (ShellLaunchContext, shell_launch_context, SHELL, LAUNCH_CONTEXT, GAppLaunchContext)

#define SHELL_TYPE_LAUNCH_CONTEXT (shell_launch_context_get_type ())

typedef struct _ShellLaunchContext ShellLaunchContext;

struct _ShellLaunchContext
{
  GAppLaunchContext parent_instance;
  char *startup_id;
};

G_DEFINE_TYPE (ShellLaunchContext, shell_launch_context,
               G_TYPE_APP_LAUNCH_CONTEXT)

static char *
shell_launch_context_get_startup_notify_id (GAppLaunchContext *launch_context,
                                            GAppInfo          *info,
                                            GList             *files)
{
  ShellLaunchContext *context = SHELL_LAUNCH_CONTEXT (launch_context);

  return g_strdup (context->startup_id);
}

static void
shell_launch_context_dispose (GObject *object)
{
  ShellLaunchContext *context = SHELL_LAUNCH_CONTEXT (object);
  g_clear_pointer (&context->startup_id, g_free);

  G_OBJECT_CLASS (shell_launch_context_parent_class)->dispose (object);
}

static void
shell_launch_context_class_init (ShellLaunchContextClass *klass)
{
  GObjectClass *obj_class = G_OBJECT_CLASS (klass);
  GAppLaunchContextClass *ctx_class = G_APP_LAUNCH_CONTEXT_CLASS (klass);

  obj_class->dispose = shell_launch_context_dispose;

  ctx_class->get_startup_notify_id = shell_launch_context_get_startup_notify_id;
}

static void
shell_launch_context_init (ShellLaunchContext *context)
{
}

static GAppLaunchContext *
shell_launch_context_new (const char *startup_id)
{
  ShellLaunchContext *context;

  context = g_object_new (SHELL_TYPE_LAUNCH_CONTEXT, NULL);
  context->startup_id = g_strdup (startup_id);

  return G_APP_LAUNCH_CONTEXT (context);
}

int
main (int argc, char *argv[])
{
  g_autoptr (GOptionContext) option_context = NULL;
  g_autoptr (GError) error = NULL;
  g_autoptr (GAppLaunchContext) launch_context = NULL;
  g_autoptr (GDesktopAppInfo) app_info = NULL;

  static char *startup_id = NULL;
  static GOptionEntry opt_entries[] =
    {
      { "startup-id", 0, 0, G_OPTION_ARG_STRING, &startup_id, "Startup ID to use", NULL },
      { NULL }
    };
  char *app_id, *action;

  option_context = g_option_context_new ("APP_ID ACTION");

  g_option_context_add_main_entries (option_context, opt_entries, NULL);

  if (!g_option_context_parse (option_context, &argc, &argv, &error))
    g_error ("option parsing failed: %s", error->message);

  if (argc != 3)
    g_error ("Usage: %s <APP_ID> <ACTION>", argv[0]);

  app_id = argv[1];
  action = argv[2];

  app_info = g_desktop_app_info_new (app_id);

  if (!app_info)
    g_error ("App %s not found", app_id);

  if (startup_id)
    launch_context = shell_launch_context_new (startup_id);

  g_desktop_app_info_launch_action (app_info, action, launch_context);

  return 0;
}
