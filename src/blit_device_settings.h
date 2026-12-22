#ifndef BLIT_DEVICE_SETTINGS_H
#define BLIT_DEVICE_SETTINGS_H

/* One device's configuration applied: input, displays, sound.
   Part of blit_server.c (ADR 0248). */

/* ADR 0067. The validate-and-apply half of a device configuration write,
   separated from the request that carries it so that a configuration
   *restored at boot* is validated by exactly the same code as one arriving by
   PATCH. A parallel loader that knew the properties for itself would drift
   from this one, and the first symptom would be a stored setting that the API
   refuses and the loader accepts.

   It also gives ADR 0067's "a stored configuration that contradicts the
   device's present kinds lies dormant" rule for free: that contradiction is
   the same 422 the PATCH returns, so a stored pointer property on a device
   the kernel now calls a keyboard is refused here and left in the document
   rather than applied or deleted.

   Nothing is mutated until everything has been validated, which is the
   property that makes a refusal leave the device as it was. */
typedef struct {
    int status;
    const char *title;
    char code[64];
    char detail[320];
} BlitConfigProblem;

static void config_problem(BlitConfigProblem *problem, int status,
                           const char *title, const char *code,
                           const char *detail)
{
    if (problem == NULL)
        return;
    problem->status = status;
    problem->title = title;
    snprintf(problem->code, sizeof(problem->code), "%s", code);
    snprintf(problem->detail, sizeof(problem->detail), "%s", detail);
}

static int apply_input_device_configuration(BlitRuntime *runtime,
                                            BlitInputDevice *device,
                                            const char *configuration,
                                            BlitConfigProblem *problem)
{
    char scalars[1024];
    const char *rejected = NULL;
    int enabled = 0;
    int enabled_requested;
    int sensitivity = 0;
    int sensitivity_requested;
    int natural_scroll = 0;
    int natural_scroll_requested;
    int tap_to_click = 0;
    int tap_to_click_requested;
    int tap_and_drag = 1;
    int tap_and_drag_requested;
    int dwt = 1;
    int dwt_requested;
    char route[512];
    char route_target[128];
    const char *route_cursor;
    int route_requested = 0;
    int route_enabled = 0;
    BlitSession *route_session = NULL;
    int repeat_delay = 0;
    int repeat_delay_requested;
    int repeat_rate = 0;
    int repeat_rate_requested;
    int caps_boot = 0;
    int caps_boot_requested;
    int num_boot = 0;
    int num_boot_requested;
    char modifiers[2048];
    const char *modifiers_cursor;
    static BlitInputDevice parsed_modifiers;
    int modifiers_requested = 0;
    char buttons[1024];
    const char *buttons_cursor;
    static BlitInputDevice parsed_buttons;
    int buttons_requested = 0;
    int scroll_step = 0;
    int scroll_step_requested;
    char acceleration[128];
    const char *acceleration_cursor;
    int acceleration_adaptive = 0;
    int acceleration_requested = 0;
    char middle_emulation[256];
    const char *middle_emulation_cursor;
    int middle_emulation_enabled = 0;
    int middle_emulation_window = 0;
    int middle_emulation_enabled_requested = 0;
    int middle_emulation_window_requested = 0;
    int middle_emulation_requested = 0;
    int deadzone = 0;
    int deadzone_requested;
    int invert_axes[BLIT_MAX_INVERT_AXES];
    int invert_axis_count = 0;
    int invert_requested;
    int changed = 0;

    /* An unknown property is refused and named. Accepting it silently is
       how a controller comes to believe it has set something it has not
       -- the same failure as issue #48, where a cell carrying its colours
       at the top level was answered with 200 and no style applied. */
    rejected = input_device_rejected_property(configuration);
    if (rejected != NULL) {
        char detail[256];
        snprintf(detail, sizeof(detail),
                 "A device configuration carries \"%s\", which is not a "
                 "writable property. GET /v1/input/devices/{id} shows each "
                 "device's own writable configuration.", rejected);
        config_problem(problem, 400, "Bad Request", "invalid_device_property",
                                detail);
        return 0;
    }
    if (!json_object_scalars(configuration, scalars, sizeof(scalars))) {
        config_problem(problem, 400, "Bad Request",
                                "invalid_device_configuration",
                                "A device configuration must be a JSON object of properties.");
        return 0;
    }
    enabled_requested = json_bool(scalars, "enabled", &enabled);
    sensitivity_requested = json_int(scalars, "sensitivity_percent",
                                     &sensitivity);
    natural_scroll_requested = json_bool(scalars, "natural_scroll",
                                         &natural_scroll);
    if (json_key_cursor(scalars, "enabled") != NULL &&
        !enabled_requested) {
        config_problem(problem, 400, "Bad Request",
                                "invalid_device_configuration",
                                "enabled must be a JSON boolean.");
        return 0;
    }
    if (json_key_cursor(scalars, "natural_scroll") != NULL &&
        !natural_scroll_requested) {
        config_problem(problem, 400, "Bad Request",
                                "invalid_device_configuration",
                                "natural_scroll must be a JSON boolean.");
        return 0;
    }
    tap_to_click_requested = json_bool(scalars, "tap_to_click",
                                       &tap_to_click);
    if (json_key_cursor(scalars, "tap_to_click") != NULL &&
        !tap_to_click_requested) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration",
                       "tap_to_click must be a JSON boolean.");
        return 0;
    }
    if (tap_to_click_requested &&
        input_device_property_applicability(device, "tap_to_click") != 1) {
        config_problem(problem, 422, "Unprocessable Entity",
                       "device_property_not_applicable",
                       "tap_to_click applies to a device Blit reads as a touchpad.");
        return 0;
    }
    tap_and_drag_requested = json_bool(scalars, "tap_and_drag",
                                       &tap_and_drag);
    if (json_key_cursor(scalars, "tap_and_drag") != NULL &&
        !tap_and_drag_requested) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration",
                       "tap_and_drag must be a JSON boolean.");
        return 0;
    }
    if (tap_and_drag_requested &&
        input_device_property_applicability(device, "tap_and_drag") != 1) {
        config_problem(problem, 422, "Unprocessable Entity",
                       "device_property_not_applicable",
                       "tap_and_drag applies to a device Blit reads as a touchpad.");
        return 0;
    }
    dwt_requested = json_bool(scalars, "disable_while_typing", &dwt);
    if (json_key_cursor(scalars, "disable_while_typing") != NULL &&
        !dwt_requested) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration",
                       "disable_while_typing must be a JSON boolean.");
        return 0;
    }
    if (dwt_requested &&
        input_device_property_applicability(device, "disable_while_typing") != 1) {
        config_problem(problem, 422, "Unprocessable Entity",
                       "device_property_not_applicable",
                       "disable_while_typing applies to a device Blit reads as a touchpad.");
        return 0;
    }
    repeat_delay_requested = json_int(scalars, "repeat_delay_ms",
                                      &repeat_delay);
    repeat_rate_requested = json_int(scalars, "repeat_rate_hz", &repeat_rate);
    caps_boot_requested = json_bool(scalars, "caps_lock_boot", &caps_boot);
    num_boot_requested = json_bool(scalars, "num_lock_boot", &num_boot);
    if ((json_key_cursor(scalars, "repeat_delay_ms") != NULL &&
         !repeat_delay_requested) ||
        (json_key_cursor(scalars, "repeat_rate_hz") != NULL &&
         !repeat_rate_requested)) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration",
                       "repeat_delay_ms and repeat_rate_hz must be integers.");
        return 0;
    }
    if ((json_key_cursor(scalars, "caps_lock_boot") != NULL &&
         !caps_boot_requested) ||
        (json_key_cursor(scalars, "num_lock_boot") != NULL &&
         !num_boot_requested)) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration",
                       "caps_lock_boot and num_lock_boot must be JSON "
                       "booleans.");
        return 0;
    }
    /* The keyboard properties follow the same rule as the pointer ones: a
       device of no known kind accepts anything, a known kind refuses what
       contradicts it. */
    if ((caps_boot_requested || num_boot_requested) &&
        input_device_property_applicability(device, "caps_lock_boot") != 1) {
        config_problem(problem, 422, "Unprocessable Entity",
                       "device_property_not_applicable",
                       "caps_lock_boot and num_lock_boot apply to a device Blit reads as a keyboard, or to one of no known kind.");
        return 0;
    }
    /* Repeat needs more than a keyboard: it needs EV_REP, because the rate is
       the kernel's and a device the kernel does not autorepeat for has none
       to set. Refusing says so, where accepting would store a number that
       changes nothing. */
    if ((repeat_delay_requested || repeat_rate_requested) &&
        input_device_property_applicability(device, "repeat_delay_ms") != 1) {
        config_problem(problem, 422, "Unprocessable Entity",
                       "device_property_not_applicable",
                       "repeat_delay_ms and repeat_rate_hz apply to a device that reports EV_REP, which this one does not; its capabilities would include \"repeat\".");
        return 0;
    }
    if (repeat_delay_requested &&
        (repeat_delay < BLIT_INPUT_REPEAT_DELAY_MIN ||
         repeat_delay > BLIT_INPUT_REPEAT_DELAY_MAX)) {
        char detail[192];
        snprintf(detail, sizeof(detail),
                 "repeat_delay_ms must be an integer from %d through %d.",
                 BLIT_INPUT_REPEAT_DELAY_MIN, BLIT_INPUT_REPEAT_DELAY_MAX);
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration", detail);
        return 0;
    }
    if (repeat_rate_requested &&
        (repeat_rate < BLIT_INPUT_REPEAT_RATE_MIN ||
         repeat_rate > BLIT_INPUT_REPEAT_RATE_MAX)) {
        char detail[192];
        snprintf(detail, sizeof(detail),
                 "repeat_rate_hz must be an integer from %d through %d.",
                 BLIT_INPUT_REPEAT_RATE_MIN, BLIT_INPUT_REPEAT_RATE_MAX);
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration", detail);
        return 0;
    }
    modifiers_cursor = json_key_cursor(configuration, "modifiers");
    if (modifiers_cursor != NULL) {
        const char *reason = NULL;
        if (input_device_property_applicability(device, "modifiers") != 1) {
            config_problem(problem, 422, "Unprocessable Entity",
                           "device_property_not_applicable",
                           "modifiers applies to a device Blit reads as a keyboard, or to one of no known kind.");
            return 0;
        }
        if (!json_object_slice(modifiers_cursor, modifiers,
                               sizeof(modifiers))) {
            config_problem(problem, 400, "Bad Request",
                           "invalid_device_modifiers",
                           "modifiers must be a JSON object of evdev code to role.");
            return 0;
        }
        memset(&parsed_modifiers, 0, sizeof(parsed_modifiers));
        if (!parse_input_modifiers(modifiers, &parsed_modifiers, &reason)) {
            config_problem(problem, 400, "Bad Request",
                           "invalid_device_modifiers",
                           reason != NULL ? reason :
                           "modifiers could not be parsed.");
            return 0;
        }
        modifiers_requested = 1;
    }
    scroll_step_requested = json_int(scalars, "scroll_step", &scroll_step);
    deadzone_requested = json_int(scalars, "deadzone_percent", &deadzone);
    if ((json_key_cursor(scalars, "scroll_step") != NULL &&
         !scroll_step_requested) ||
        (json_key_cursor(scalars, "deadzone_percent") != NULL &&
         !deadzone_requested)) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration",
                       "scroll_step and deadzone_percent must be integers.");
        return 0;
    }
    invert_requested = json_int_array(configuration, "invert_axes",
                                      invert_axes, BLIT_MAX_INVERT_AXES,
                                      &invert_axis_count);
    if (invert_requested < 0) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration",
                       "invert_axes must be an array of at most 16 evdev "
                       "absolute-axis codes.");
        return 0;
    }
    buttons_cursor = json_key_cursor(configuration, "buttons");
    acceleration_cursor = json_key_cursor(configuration, "acceleration");
    if (buttons_cursor != NULL || acceleration_cursor != NULL ||
        scroll_step_requested) {
        if (input_device_property_applicability(device, "buttons") != 1) {
            config_problem(problem, 422, "Unprocessable Entity",
                           "device_property_not_applicable",
                           "buttons, scroll_step and acceleration apply to a device Blit reads as a pointer, or to one of no known kind.");
            return 0;
        }
    }
    if ((deadzone_requested || invert_requested > 0) &&
        input_device_property_applicability(device, "deadzone_percent") != 1) {
        config_problem(problem, 422, "Unprocessable Entity",
                       "device_property_not_applicable",
                       "deadzone_percent and invert_axes apply to a device Blit reads as a gamepad, or to one of no known kind.");
        return 0;
    }
    if (scroll_step_requested &&
        (scroll_step < 1 || scroll_step > BLIT_INPUT_SCROLL_STEP_MAX)) {
        char detail[160];
        snprintf(detail, sizeof(detail),
                 "scroll_step must be an integer from 1 through %d.",
                 BLIT_INPUT_SCROLL_STEP_MAX);
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration", detail);
        return 0;
    }
    if (deadzone_requested &&
        (deadzone < 0 || deadzone > BLIT_INPUT_DEADZONE_MAX)) {
        char detail[160];
        snprintf(detail, sizeof(detail),
                 "deadzone_percent must be an integer from 0 through %d.",
                 BLIT_INPUT_DEADZONE_MAX);
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration", detail);
        return 0;
    }
    if (invert_requested > 0) {
        int i;
        for (i = 0; i < invert_axis_count; ++i)
            if (invert_axes[i] < 0 || invert_axes[i] > ABS_MAX) {
                config_problem(problem, 400, "Bad Request",
                               "invalid_device_configuration",
                               "every entry of invert_axes must be an evdev absolute-axis code.");
                return 0;
            }
    }
    if (acceleration_cursor != NULL) {
        char profile[32];
        if (!json_object_slice(acceleration_cursor, acceleration,
                               sizeof(acceleration)) ||
            !json_string(acceleration, "profile", profile,
                         sizeof(profile))) {
            config_problem(problem, 400, "Bad Request",
                           "invalid_device_acceleration",
                           "acceleration must be a JSON object with a profile of flat or adaptive.");
            return 0;
        }
        if (strcmp(profile, "flat") == 0)
            acceleration_adaptive = 0;
        else if (strcmp(profile, "adaptive") == 0)
            acceleration_adaptive = 1;
        else {
            config_problem(problem, 400, "Bad Request",
                           "invalid_device_acceleration",
                           "an acceleration profile must be flat or adaptive.");
            return 0;
        }
        acceleration_requested = 1;
    }
    middle_emulation_cursor = json_key_cursor(configuration,
                                               "middle_button_emulation");
    if (middle_emulation_cursor != NULL) {
        const char *rejected_middle;
        if (input_device_property_applicability(
                device, "middle_button_emulation") != 1) {
            config_problem(problem, 422, "Unprocessable Entity",
                           "device_property_not_applicable",
                           "middle_button_emulation applies to a device Blit reads as a pointer, or to one of no known kind.");
            return 0;
        }
        if (!json_object_slice(middle_emulation_cursor, middle_emulation,
                                sizeof(middle_emulation))) {
            config_problem(problem, 400, "Bad Request",
                           "invalid_middle_button_emulation",
                           "middle_button_emulation must be an object with enabled and window_ms.");
            return 0;
        }
        rejected_middle = middle_button_emulation_rejected_property(
            middle_emulation);
        if (rejected_middle != NULL) {
            config_problem(problem, 400, "Bad Request",
                           "invalid_device_property",
                           "middle_button_emulation accepts only enabled and window_ms.");
            return 0;
        }
        middle_emulation_enabled_requested = json_bool(
            middle_emulation, "enabled", &middle_emulation_enabled);
        middle_emulation_window_requested = json_int(
            middle_emulation, "window_ms", &middle_emulation_window);
        if (!middle_emulation_enabled_requested ||
            !middle_emulation_window_requested) {
            config_problem(problem, 400, "Bad Request",
                           "invalid_middle_button_emulation",
                           "middle_button_emulation requires boolean enabled and integer window_ms.");
            return 0;
        }
        if (middle_emulation_window < BLIT_MIDDLE_BUTTON_WINDOW_MIN ||
            middle_emulation_window > BLIT_MIDDLE_BUTTON_WINDOW_MAX) {
            char detail[192];
            snprintf(detail, sizeof(detail),
                     "middle_button_emulation.window_ms must be an integer from %d through %d.",
                     BLIT_MIDDLE_BUTTON_WINDOW_MIN,
                     BLIT_MIDDLE_BUTTON_WINDOW_MAX);
            config_problem(problem, 400, "Bad Request",
                           "invalid_middle_button_emulation", detail);
            return 0;
        }
        middle_emulation_requested = 1;
    }
    if (buttons_cursor != NULL) {
        const char *reason = NULL;
        if (!json_object_slice(buttons_cursor, buttons, sizeof(buttons))) {
            config_problem(problem, 400, "Bad Request",
                           "invalid_device_buttons",
                           "buttons must be a JSON object of evdev code to button.");
            return 0;
        }
        memset(&parsed_buttons, 0, sizeof(parsed_buttons));
        if (!parse_input_buttons(buttons, &parsed_buttons, &reason)) {
            config_problem(problem, 400, "Bad Request",
                           "invalid_device_buttons",
                           reason != NULL ? reason :
                           "buttons could not be parsed.");
            return 0;
        }
        buttons_requested = 1;
    }
    if ((sensitivity_requested || natural_scroll_requested) &&
        input_device_property_applicability(device,
                                            "sensitivity_percent") != 1) {
        config_problem(problem, 422, "Unprocessable Entity",
                                "device_property_not_applicable",
                                "sensitivity_percent and natural_scroll apply to a device Blit reads as a pointer, or to one of no known kind.");
        return 0;
    }
    route_cursor = json_key_cursor(configuration, "route");
    if (route_cursor != NULL) {
        const char *route_rejected;
        int target_present;
        if (!json_object_slice(route_cursor, route, sizeof(route))) {
            config_problem(problem, 400, "Bad Request", "invalid_device_route",
                                    "route must be a JSON object with target_session_id and enabled.");
            return 0;
        }
        route_rejected = input_route_rejected_property(route);
        if (route_rejected != NULL) {
            char detail[256];
            snprintf(detail, sizeof(detail),
                     "A device route carries \"%s\", which is not a "
                     "writable property. Writable: target_session_id and "
                     "enabled.", route_rejected);
            config_problem(problem, 400, "Bad Request",
                                    "invalid_device_property", detail);
            return 0;
        }
        target_present = json_key_cursor(route,
                                         "target_session_id") != NULL;
        route_target[0] = '\0';
        if (!json_bool(route, "enabled", &route_enabled) ||
            (target_present &&
             (!json_string(route, "target_session_id", route_target,
                           sizeof(route_target)) ||
              strncmp(route_target, "session-", 8) != 0))) {
            config_problem(problem, 400, "Bad Request", "invalid_device_route",
                                    "A device route requires an enabled boolean and, to set a route, a session-N target_session_id. Omit the target to remove the route.");
            return 0;
        }
        /* A route with no target is removed. Without this a device can be
           routed and un-enabled but never un-routed, so a controller
           could not put a device back the way it found it. */
        if (!target_present) {
            if (route_enabled) {
                config_problem(problem, 400, "Bad Request",
                                        "invalid_device_route",
                                        "A route with no target_session_id cannot be enabled.");
                return 0;
            }
        } else {
            route_session = find_session_id(runtime,
                strtoull(route_target + 8, NULL, 10));
            if (route_session == NULL) {
                config_problem(problem, 400, "Bad Request",
                                        "invalid_device_route",
                                        "A device route target session does not exist.");
                return 0;
            }
            /* The same rule PUT /v1/input/routes/{id} applies: an enabled
               route needs a live target, or it is a route to nowhere that
               silently swallows the device's input. */
            refresh_session_state(runtime, route_session);
            if (route_enabled &&
                strcmp(route_session->state, "running") != 0) {
                config_problem(problem, 409, "Conflict",
                                        "input_route_target_stopped",
                                        "An enabled device route requires a live target session.");
                return 0;
            }
        }
        route_requested = 1;
    }
    if (sensitivity_requested &&
        (sensitivity < BLIT_INPUT_SENSITIVITY_MIN ||
         sensitivity > BLIT_INPUT_SENSITIVITY_MAX)) {
        char detail[192];
        snprintf(detail, sizeof(detail),
                 "sensitivity_percent must be an integer from %d through %d.",
                 BLIT_INPUT_SENSITIVITY_MIN, BLIT_INPUT_SENSITIVITY_MAX);
        config_problem(problem, 400, "Bad Request",
                                "invalid_device_configuration", detail);
        return 0;
    }
    if (enabled_requested && enabled != device->enabled) {
        device->enabled = enabled;
        changed = 1;
        if (!enabled)
            release_input_device_fds(runtime, device->node);
        else
            runtime->evdev_rescan_requested = 1;
    }
    if (sensitivity_requested &&
        sensitivity != device->sensitivity_percent) {
        device->sensitivity_percent = sensitivity;
        changed = 1;
    }
    if (natural_scroll_requested &&
        natural_scroll != device->natural_scroll) {
        device->natural_scroll = natural_scroll;
        changed = 1;
    }
    if (repeat_delay_requested || repeat_rate_requested) {
        int delay = repeat_delay_requested ? repeat_delay :
            (device->repeat_delay_ms > 0 ? device->repeat_delay_ms : 250);
        int period = repeat_rate_requested ?
            input_repeat_period_for_rate(repeat_rate) :
            (device->repeat_period_ms > 0 ? device->repeat_period_ms : 33);
        device->repeat_configured = 1;
        device->repeat_delay_ms = delay;
        device->repeat_period_ms = period;
        input_device_apply_repeat(runtime, device);
        changed = 1;
    }
    if (buttons_requested &&
        (parsed_buttons.button_count != device->button_count ||
         memcmp(parsed_buttons.button_codes, device->button_codes,
                sizeof(device->button_codes)) != 0 ||
         memcmp(parsed_buttons.button_targets, device->button_targets,
                sizeof(device->button_targets)) != 0)) {
        device->button_count = parsed_buttons.button_count;
        memcpy(device->button_codes, parsed_buttons.button_codes,
               sizeof(device->button_codes));
        memcpy(device->button_targets, parsed_buttons.button_targets,
               sizeof(device->button_targets));
        changed = 1;
    }
    if (scroll_step_requested && scroll_step != device->scroll_step) {
        device->scroll_step = scroll_step;
        changed = 1;
    }
    if (tap_to_click_requested && tap_to_click != device->tap_to_click) {
        device->tap_to_click = tap_to_click;
        changed = 1;
    }
    if (tap_and_drag_requested && !tap_and_drag != device->tap_drag_off) {
        device->tap_drag_off = !tap_and_drag;
        changed = 1;
    }
    if (dwt_requested && !dwt != device->dwt_off) {
        device->dwt_off = !dwt;
        changed = 1;
    }
    if (acceleration_requested &&
        acceleration_adaptive != device->acceleration_adaptive) {
        device->acceleration_adaptive = acceleration_adaptive;
        changed = 1;
    }
    if (middle_emulation_requested &&
        (middle_emulation_enabled !=
             device->middle_button_emulation_enabled ||
         middle_emulation_window != device->middle_button_window_ms)) {
        /* A configuration change cannot strand a press that was already
           deferred under the old policy. Flush it through the same raw path
           before replacing the policy. */
        flush_middle_button_pending(runtime, device);
        if (!middle_emulation_enabled && device->middle_emulated_down) {
            dispatch_pointer_button_from_device(runtime, device,
                                                BLIT_POINTER_BUTTON_MIDDLE,
                                                0, "api-pointer");
            device->middle_emulated_down = 0;
        }
        device->middle_suppressed_buttons = 0;
        device->middle_button_emulation_enabled =
            middle_emulation_enabled;
        device->middle_button_window_ms = middle_emulation_window;
        changed = 1;
    }
    if (deadzone_requested && deadzone != device->deadzone_percent) {
        device->deadzone_percent = deadzone;
        changed = 1;
    }
    if (invert_requested > 0) {
        int i;
        int differs = invert_axis_count != device->invert_axis_count;
        for (i = 0; !differs && i < invert_axis_count; ++i)
            differs = device->invert_axes[i] !=
                (unsigned short)invert_axes[i];
        if (differs) {
            device->invert_axis_count = invert_axis_count;
            memset(device->invert_axes, 0, sizeof(device->invert_axes));
            for (i = 0; i < invert_axis_count; ++i)
                device->invert_axes[i] = (unsigned short)invert_axes[i];
            changed = 1;
        }
    }
    if (caps_boot_requested && device->caps_lock_boot != caps_boot) {
        device->caps_lock_boot = caps_boot;
        changed = 1;
    }
    if (num_boot_requested && device->num_lock_boot != num_boot) {
        device->num_lock_boot = num_boot;
        changed = 1;
    }
    if (caps_boot_requested || num_boot_requested)
        input_device_apply_locks(runtime, device);
    if (modifiers_requested &&
        (parsed_modifiers.modifier_count != device->modifier_count ||
         memcmp(parsed_modifiers.modifier_codes, device->modifier_codes,
                sizeof(device->modifier_codes)) != 0 ||
         memcmp(parsed_modifiers.modifier_roles, device->modifier_roles,
                sizeof(device->modifier_roles)) != 0)) {
        device->modifier_count = parsed_modifiers.modifier_count;
        memcpy(device->modifier_codes, parsed_modifiers.modifier_codes,
               sizeof(device->modifier_codes));
        memcpy(device->modifier_roles, parsed_modifiers.modifier_roles,
               sizeof(device->modifier_roles));
        /* The held keys mean other logical keys now: the state made again. */
        input_device_xkb_rebuild(device);
        changed = 1;
    }
    if (route_requested &&
        (strcmp(device->route_target, route_target) != 0 ||
         route_enabled != device->route_enabled)) {
        snprintf(device->route_target, sizeof(device->route_target), "%s",
                 route_target);
        device->route_enabled = route_enabled;
        changed = 1;
    }
    if (changed) {
        ++device->revision;
        ++runtime->input_devices_revision;
        broadcast_input_device_changed(runtime, device, "configured");
    }
    return 1;
}

/* Which PCMs of this card share its mixer. The sharing is the whole reason
   the mixer is its own resource, so it is reported rather than implied:
   without it a controller showing four HDMI outputs would present four volume
   sliders and be surprised when they moved together (issue #68). */
static size_t audio_card_sharers_json(const BlitRuntime *runtime,
                                      const BlitAudioCard *card, char *out,
                                      size_t capacity, size_t *used)
{
    int first = 1;
    int i;

    json_appendf(out, capacity, used, "[");
    for (i = 0; i < BLIT_MAX_AUDIO_DEVICES; ++i) {
        const BlitAudioDevice *audio = &runtime->audio_devices[i];
        if (!audio->used || audio->card != card->card)
            continue;
        json_appendf(out, capacity, used, "%s\"%s\"", first ? "" : ",",
                     audio->id);
        first = 0;
    }
    json_appendf(out, capacity, used, "]");
    return *used;
}

static size_t audio_card_item_json(const BlitRuntime *runtime,
                                   const BlitAudioCard *card, char *body,
                                   size_t capacity)
{
    size_t used = 0;
    int volume_index = audio_card_resolve(card, "Volume");
    int mute_index = audio_card_resolve(card, "Switch");
    int i;

    body[0] = '\0';
    json_appendf(body, capacity, &used,
                 "{\"id\":\"%s\",\"class\":\"audio-card\",\"card\":%d,"
                 "\"state\":{\"present\":%s,\"control_accessible\":%s},"
                 "\"control_count\":%d,\"controls_truncated\":%s,"
                 "\"shares_controls_with\":",
                 card->card_id, card->card,
                 card->present ? "true" : "false",
                 card->control_accessible ? "true" : "false",
                 card->control_count,
                 card->controls_truncated ? "true" : "false");
    audio_card_sharers_json(runtime, card, body, capacity, &used);
    json_appendf(body, capacity, &used, ",\"controls\":[");
    for (i = 0; i < card->listed; ++i) {
        const BlitAudioControl *element = &card->controls[i];
        int channel;
        char escaped[128];
        json_escape(element->name, escaped, sizeof(escaped));
        json_appendf(body, capacity, &used,
                     "%s{\"name\":\"%s\",\"index\":%d,\"type\":\"%s\","
                     "\"channels\":%d,\"writable\":%s,\"minimum\":%d,"
                     "\"maximum\":%d,\"step\":%d,\"values\":[",
                     i == 0 ? "" : ",", escaped, element->index,
                     audio_control_type_name(element->type),
                     element->channels,
                     element->writable ? "true" : "false",
                     element->minimum, element->maximum, element->step);
        for (channel = 0; channel < element->value_count; ++channel)
            json_appendf(body, capacity, &used, "%s%d",
                         channel == 0 ? "" : ",", element->values[channel]);
        json_appendf(body, capacity, &used, "]");
        /* A percentage only where one means something. An enumerated or bytes
           element has values, not a magnitude. */
        if ((element->type == SNDRV_CTL_ELEM_TYPE_INTEGER ||
             element->type == SNDRV_CTL_ELEM_TYPE_BOOLEAN) &&
            element->value_count > 0)
            json_appendf(body, capacity, &used, ",\"percent\":%d",
                         blit_audio_percent_for_raw(element->values[0],
                                                     element->minimum,
                                                     element->maximum));
        json_appendf(body, capacity, &used, "}");
    }
    json_appendf(body, capacity, &used, "],\"configuration\":{");
    /* volume and mute are present only where the rule resolves them. A card
       with both "Mic Playback Volume" and "Speaker Playback Volume" and no
       Master is genuinely ambiguous, and guessing would adjust the wrong one
       -- so they are absent and the controller names the element itself. */
    if (volume_index >= 0) {
        const BlitAudioControl *element = &card->controls[volume_index];
        json_appendf(body, capacity, &used,
                     "\"volume_percent\":%d,\"volume_control\":\"%s\"",
                     element->value_count > 0 ?
                         blit_audio_percent_for_raw(element->values[0],
                                                     element->minimum,
                                                     element->maximum) : 0,
                     element->name);
    }
    if (mute_index >= 0) {
        const BlitAudioControl *element = &card->controls[mute_index];
        /* An ALSA playback switch is on when audible, so mute is its
           inverse. Reporting the switch as "mute" without inverting it is a
           bug a control panel cannot see. */
        json_appendf(body, capacity, &used,
                     "%s\"mute\":%s,\"mute_control\":\"%s\"",
                     volume_index >= 0 ? "," : "",
                     element->value_count > 0 && element->values[0] == 0 ?
                         "true" : "false",
                     element->name);
    }
    json_appendf(body, capacity, &used, "},\"revision\":%llu}",
                 card->revision);
    return used;
}

static void audio_cards_json(BlitRuntime *runtime, char *body, size_t capacity)
{
    size_t used = 0;
    int first = 1;
    int i;

    json_appendf(body, capacity, &used,
                 "{\"revision\":%llu,\"cards\":[",
                 runtime->audio_cards_revision);
    for (i = 0; i < BLIT_MAX_AUDIO_CARDS; ++i) {
        static char item[8192];
        if (!runtime->audio_cards[i].used)
            continue;
        audio_card_item_json(runtime, &runtime->audio_cards[i], item,
                             sizeof(item));
        json_appendf(body, capacity, &used, "%s%s", first ? "" : ",", item);
        first = 0;
    }
    json_appendf(body, capacity, &used, "]}");
}

/* ---- issue #69: applying a display setting ----------------------------- */

static const char *display_rejected_property(const char *configuration)
{
    static const char *const writable[] = {
        "rotation", "brightness_percent", "zoom", "mode"
    };

    return json_rejected_property(configuration, writable,
                                  sizeof(writable) / sizeof(writable[0]));
}

/* ADR 0204: a member that is a whole number and nothing more, so 150.5
   is not read as 150. */
static int json_whole_number(const char *json, const char *key, int *value)
{
    const char *cursor = json_value_cursor(json, key);
    char *end;
    long number;
    if (cursor == NULL)
        return 0;
    if (*cursor < '0' || *cursor > '9')
        return 0;
    number = strtol(cursor, &end, 10);
    end = (char *)json_space(end);
    if ((*end != ',' && *end != '}' && *end != '\0') || number > 100000)
        return 0;
    *value = (int)number;
    return 1;
}

/* ADR 0204: the zooms a display takes, in percent, every 25 from 100
   (none) to 400; the Control Panel sets it with a slider. */
static int display_zoom_valid(int zoom)
{
    return zoom >= 100 && zoom <= 400 && zoom % 25 == 0;
}

/* A display's zoom: its logical rectangle, from its mode, and the
   compositor's. Displays that sat against its right or bottom edge are
   moved to the new edge, so the arrangement stays joined and the pointer
   still crosses. The panes and sessions follow where the caller re-lays
   them: at boot and on hotplug that comes after, on a PATCH at once. */
static void display_apply_zoom(BlitRuntime *runtime, int display_index, int zoom)
{
    BlitDisplay *display = &runtime->displays[display_index];
    int right = display->bounds.x + display->bounds.w;
    int bottom = display->bounds.y + display->bounds.h;
    int i;
    display->zoom = zoom > 100 ? zoom : 0;
    set_display_geometry(display, display->bounds.x, display->bounds.y,
                         display->physical_width, display->physical_height);
    blit_kms_set_zoom(runtime->kms, display_index, zoom);
    for (i = 0; i < runtime->display_count; ++i) {
        BlitDisplay *other = &runtime->displays[i];
        int moved = 0;
        if (i == display_index || other->bounds.w < 1)
            continue;
        if (other->bounds.x == right && right != display->bounds.x + display->bounds.w) {
            other->bounds.x = display->bounds.x + display->bounds.w;
            moved = 1;
        }
        if (other->bounds.y == bottom && bottom != display->bounds.y + display->bounds.h) {
            other->bounds.y = display->bounds.y + display->bounds.h;
            moved = 1;
        }
        if (moved)
            blit_kms_set_display_position(runtime->kms, i, other->bounds.x, other->bounds.y);
    }
}

static int apply_display_rotation(BlitRuntime *runtime, int display_index,
                                  int rotation, BlitConfigProblem *problem)
{
    (void)display_index;
    if (rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270) {
        config_problem(problem, 400, "Bad Request", "invalid_display_rotation",
                       "rotation must be 0, 90, 180, or 270. It is the "
                       "clockwise angle Blit rotates the image by, so at 90 "
                       "what was drawn at the top-left appears at the "
                       "top-right of the panel.");
        return 0;
    }
    /* 0 is what every display is; anything else needs a transform native
       KMS does not have. */
    if (rotation == 0)
        return 1;
    (void)runtime;
    config_problem(problem, 422, "Unprocessable Entity",
                   "display_rotation_unsupported",
                   "Native KMS composes straight into the connector's "
                   "framebuffer and has no rotation transform, so this "
                   "display does not list `rotation` among its capabilities.");
    return 0;
}

/* Gitea #60: a mode as written -- "auto" (the preferred), "WxH" (the
   highest refresh at that size) or "WxH@Hz" -- read into its parts; 0 for
   anything else. */
static int display_mode_parse(const char *text, int *width, int *height, double *hz)
{
    char *end;
    long w, h;
    *width = *height = 0;
    *hz = 0;
    if (strcmp(text, "auto") == 0 || text[0] == '\0') return 1;
    w = strtol(text, &end, 10);
    if (end == text || *end != 'x' || w < 1 || w > 16384) return 0;
    text = end + 1;
    h = strtol(text, &end, 10);
    if (end == text || h < 1 || h > 16384) return 0;
    if (*end == '@') {
        text = end + 1;
        *hz = strtod(text, &end);
        if (end == text || *hz <= 0 || *hz > 1000) return 0;
    }
    if (*end != '\0') return 0;
    *width = (int)w;
    *height = (int)h;
    return 1;
}

/* Whether the display lists that mode (a refresh within half a hertz). */
static int display_lists_mode(const BlitDisplay *display, int width, int height, double hz)
{
    int i;
    if (width == 0) return 1;
    for (i = 0; i < display->mode_count; ++i)
        if (display->modes[i].width == width && display->modes[i].height == height &&
            (hz <= 0 || (display->modes[i].refresh_hz - hz < 0.5 && hz - display->modes[i].refresh_hz < 0.5)))
            return 1;
    return 0;
}

static void reconcile_kms_topology(BlitRuntime *runtime);

/* Gitea #60: each stored display's kept mode wished on its connector before
   the outputs first come up, so a start is one modeset at that mode, not
   the preferred one and then this. Keys are connector names; one that is
   not a connector here wishes nothing that matters. */
static void display_wish_stored_modes(BlitRuntime *runtime)
{
    const char *cursor;
    char key[128], value[512], mode[48];
    int w, h;
    double hz;
    if (runtime->kms == NULL || !runtime->settings_enabled) return;
    cursor = json_key_cursor(runtime->settings_document, "displays");
    if (cursor == NULL) return;
    while (*cursor != '\0' && *cursor != '{') ++cursor;
    if (*cursor != '{') return;
    ++cursor;
    while ((cursor = json_next_member(cursor, key, sizeof(key), value, sizeof(value))) != NULL)
        if (value[0] == '{' && json_string(value, "mode", mode, sizeof(mode)) &&
            display_mode_parse(mode, &w, &h, &hz) && w > 0)
            blit_kms_wish_mode(runtime->kms, key, w, h, hz);
}

/* The display's connector to `text` (parsed already valid) and every
   output rebuilt as needed; on failure the connector is put back to
   `previous` and 0 is returned with why in `why`. */
static int display_set_mode(BlitRuntime *runtime, int display_index, const char *text, const char *previous,
                            char *why, size_t why_capacity)
{
    char connector[64];
    uint32_t order[BLIT_MAX_DISPLAYS];
    int w, h, ok, i, count = runtime->display_count;
    double hz;
    for (i = 0; i < count; ++i) order[i] = (uint32_t)runtime->displays[i].id;
    snprintf(connector, sizeof(connector), "%s", runtime->displays[display_index].connector);
    display_mode_parse(text, &w, &h, &hz);
    blit_kms_wish_mode(runtime->kms, connector, w, h, hz);
    ok = blit_kms_apply_modes(runtime->kms, why, why_capacity) == 0;
    if (!ok) {
        display_mode_parse(previous, &w, &h, &hz);
        blit_kms_wish_mode(runtime->kms, connector, w, h, hz);
        blit_kms_apply_modes(runtime->kms, NULL, 0);
        blit_kms_keep_order(runtime->kms, order, count);
    }
    reconcile_kms_topology(runtime);
    return ok;
}

/* How long a mode is on trial before it reverts, unless kept (Gitea #60). */
static unsigned long long display_mode_trial_us(void)
{
    const char *configured = getenv("BLIT_DISPLAY_MODE_TRIAL_MS");
    long ms = configured != NULL ? strtol(configured, NULL, 10) : 15000;
    if (ms < 100 || ms > 600000) ms = 15000;
    return (unsigned long long)ms * 1000ULL;
}

/* A stored configuration is applied, not tried: set by its two callers. */
static int display_configuration_stored;

static int apply_display_configuration(BlitRuntime *runtime,
                                       int display_index,
                                       const char *configuration,
                                       BlitConfigProblem *problem)
{
    BlitDisplay *display = &runtime->displays[display_index];
    char scalars[512];
    const char *rejected;
    int rotation = 0;
    int rotation_requested;
    int brightness = 0;
    int brightness_requested;
    int zoom = 100;
    int zoom_requested;

    if (!json_object_scalars(configuration, scalars, sizeof(scalars))) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_display_configuration",
                       "A display configuration must be a JSON object of "
                       "properties.");
        return 0;
    }
    rejected = display_rejected_property(configuration);
    if (rejected != NULL) {
        char detail[320];
        snprintf(detail, sizeof(detail),
                 "A display configuration carries \"%s\", which is not a "
                 "writable property. Writable: mode, zoom, rotation (0 only) "
                 "and brightness_percent where a backlight exists; "
                 "`capabilities` says which this display can perform.", rejected);
        config_problem(problem, 400, "Bad Request", "invalid_display_property",
                       detail);
        return 0;
    }
    rotation_requested = json_int(scalars, "rotation", &rotation);
    brightness_requested = json_int(scalars, "brightness_percent",
                                    &brightness);
    if ((json_key_cursor(scalars, "rotation") != NULL &&
         !rotation_requested) ||
        (json_key_cursor(scalars, "brightness_percent") != NULL &&
         !brightness_requested)) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_display_configuration",
                       "rotation and brightness_percent must be integers.");
        return 0;
    }
    zoom_requested = json_whole_number(scalars, "zoom", &zoom);
    if (json_key_cursor(scalars, "zoom") != NULL &&
        (!zoom_requested || !display_zoom_valid(zoom))) {
        config_problem(problem, 400, "Bad Request", "invalid_display_zoom",
                       "zoom is a percentage, a multiple of 25 from 100 "
                       "(none) through 400.");
        return 0;
    }
    if (brightness_requested && (brightness < 0 || brightness > 100)) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_display_configuration",
                       "brightness_percent must be an integer from 0 "
                       "through 100.");
        return 0;
    }
    if (brightness_requested && display->backlight[0] == '\0') {
        config_problem(problem, 422, "Unprocessable Entity",
                       "display_brightness_unsupported",
                       "No backlight is attributed to this display, so it "
                       "does not list `brightness` among its capabilities. A "
                       "backlight is attributed only when the host has "
                       "exactly one backlight and one display, because sysfs "
                       "does not say which panel a backlight drives.");
        return 0;
    }
    if (rotation_requested &&
        !apply_display_rotation(runtime, display_index, rotation, problem))
        return 0;
    if (brightness_requested &&
        display_write_brightness(display, brightness) < 0) {
        config_problem(problem, 500, "Internal Server Error",
                       "display_brightness_write_failed",
                       "The backlight's brightness attribute could not be "
                       "written.");
        return 0;
    }
    if (zoom_requested && zoom != (display->zoom > 100 ? display->zoom : 100))
        display_apply_zoom(runtime, display_index, zoom);
    {
        char mode[48], why[160];
        int w, h;
        double hz;
        /* An object or array is no mode: refused, not dropped with the
           other non-scalars. */
        if (json_key_cursor(configuration, "mode") != NULL && json_key_cursor(scalars, "mode") == NULL) {
            config_problem(problem, 400, "Bad Request", "invalid_display_mode",
                           "mode is a string: \"auto\", \"WxH\", \"WxH@Hz\" or \"keep\".");
            return 0;
        }
        if (json_key_cursor(scalars, "mode") != NULL) {
            if (!json_string(scalars, "mode", mode, sizeof(mode)) ||
                (strcmp(mode, "keep") != 0 && !display_mode_parse(mode, &w, &h, &hz))) {
                config_problem(problem, 400, "Bad Request", "invalid_display_mode",
                               "mode is \"auto\" (the display's preferred), \"WxH\" (the highest "
                               "refresh at that size), \"WxH@Hz\", or \"keep\" for the mode on "
                               "trial.");
                return 0;
            }
            if (runtime->kms == NULL || display->connector[0] == '\0') {
                config_problem(problem, 422, "Unprocessable Entity", "display_mode_unsupported",
                               "This display has no KMS connector to set a mode on.");
                return 0;
            }
            if (strcmp(mode, "keep") == 0) {
                if (display_configuration_stored) return 1;
                if (!display->mode_trial) {
                    config_problem(problem, 409, "Conflict", "display_mode_not_on_trial",
                                   "No mode is on trial on this display: \"keep\" confirms one set "
                                   "within the last trial period.");
                    return 0;
                }
                display->mode_trial = 0;
                snprintf(display->mode_kept, sizeof(display->mode_kept), "%s",
                         strcmp(display->mode_trial_value, "auto") == 0 ? "" : display->mode_trial_value);
                return 1;
            }
            if (!display_lists_mode(display, w, h, hz)) {
                config_problem(problem, 422, "Unprocessable Entity", "display_mode_unlisted",
                               "The display does not list that mode: GET it and choose one of its "
                               "modes.");
                return 0;
            }
            if (display_configuration_stored) {
                /* At start or a hot-plug: the connector was wished it before
                   its output came up (display_wish_stored_modes), so the
                   output is at it already. Only recorded here -- rebuilding
                   from inside the reconcile that calls this would run a
                   reconcile over a half-filled display list. */
                snprintf(display->mode_kept, sizeof(display->mode_kept), "%s",
                         strcmp(mode, "auto") == 0 ? "" : mode);
                blit_kms_wish_mode(runtime->kms, display->connector, w, h, hz);
                (void)why;
                return 1;
            }
            {
                char previous[32], value[32];
                int index_kept = display_index;
                snprintf(previous, sizeof(previous), "%s",
                         display->mode_trial ? display->mode_previous :
                         display->mode_kept[0] ? display->mode_kept : "auto");
                snprintf(value, sizeof(value), "%s", mode);
                if (!display_set_mode(runtime, display_index, value, previous, why, sizeof(why))) {
                    char detail[256];
                    snprintf(detail, sizeof(detail), "The display could not be brought up at %s (%s); it "
                             "is back at %s.", value, why, previous);
                    config_problem(problem, 422, "Unprocessable Entity", "display_mode_failed", detail);
                    return 0;
                }
                /* The reconcile keeps the display where it was in the list. */
                display = &runtime->displays[index_kept];
                display->mode_trial = 1;
                display->mode_trial_until_us = monotonic_us() + display_mode_trial_us();
                snprintf(display->mode_trial_value, sizeof(display->mode_trial_value), "%s", value);
                snprintf(display->mode_previous, sizeof(display->mode_previous), "%s", previous);
                diagnostic_log(runtime, "info", "display_mode_trial", value);
            }
        }
    }
    return 1;
}

/* A mode on trial and not kept goes back (Gitea #60): the screen may be
   dark, and only a revert nobody has to ask for brings it back. */
static void display_mode_trial_check(BlitRuntime *runtime)
{
    int i;
    for (i = 0; i < runtime->display_count; ++i) {
        BlitDisplay *display = &runtime->displays[i];
        char why[160], detail[192];
        if (!display->mode_trial || monotonic_us() < display->mode_trial_until_us) continue;
        display->mode_trial = 0;
        snprintf(detail, sizeof(detail), "%s not kept; back to %s", display->mode_trial_value,
                 display->mode_previous);
        display_set_mode(runtime, i, display->mode_previous, "auto", why, sizeof(why));
        diagnostic_log(runtime, "warning", "display_mode_reverted", detail);
        fprintf(stderr, "blit: display %s: mode %s\n", runtime->displays[i].connector, detail);
        return;   /* the list may have changed: the next pass sees the rest */
    }
}

static const char *audio_card_rejected_property(const char *configuration)
{
    static const char *const writable[] = {
        "volume_percent", "mute", "controls"
    };

    return json_rejected_property(configuration, writable,
                                  sizeof(writable) / sizeof(writable[0]));
}

static int apply_audio_card_configuration(BlitRuntime *runtime,
                                          BlitAudioCard *card,
                                          const char *configuration,
                                          BlitConfigProblem *problem)
{
    char scalars[512];
    const char *rejected;
    char controls[1024];
    const char *controls_cursor;
    int volume = 0;
    int volume_requested;
    int mute = 0;
    int mute_requested;
    int changed = 0;

    (void)runtime;
    if (!json_object_scalars(configuration, scalars, sizeof(scalars))) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration",
                       "A card configuration must be a JSON object of "
                       "properties.");
        return 0;
    }
    rejected = audio_card_rejected_property(configuration);
    if (rejected != NULL) {
        char detail[256];
        snprintf(detail, sizeof(detail),
                 "A card configuration carries \"%s\", which is not a "
                 "writable property. Writable: volume_percent, mute, and "
                 "controls.", rejected);
        config_problem(problem, 400, "Bad Request", "invalid_device_property",
                       detail);
        return 0;
    }
    if (!card->control_accessible) {
        config_problem(problem, 409, "Conflict", "audio_control_unavailable",
                       "This card's control device cannot be read, so it has no mixer to write. state.control_accessible says so.");
        return 0;
    }
    volume_requested = json_int(scalars, "volume_percent", &volume);
    mute_requested = json_bool(scalars, "mute", &mute);
    if ((json_key_cursor(scalars, "volume_percent") != NULL &&
         !volume_requested) ||
        (json_key_cursor(scalars, "mute") != NULL && !mute_requested)) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration",
                       "volume_percent must be an integer and mute a JSON "
                       "boolean.");
        return 0;
    }
    if (volume_requested && (volume < 0 || volume > 100)) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration",
                       "volume_percent must be an integer from 0 through 100.");
        return 0;
    }
    if (volume_requested) {
        int index = audio_card_resolve(card, "Volume");
        if (index < 0) {
            config_problem(problem, 422, "Unprocessable Entity",
                           "audio_control_ambiguous",
                           "This card has no single playback volume to mean: name the element under controls instead. volume_control is absent for exactly this reason.");
            return 0;
        }
        if (!card->controls[index].writable) {
            config_problem(problem, 422, "Unprocessable Entity",
                           "audio_control_read_only",
                           "The card reports its playback volume as read-only.");
            return 0;
        }
        if (!audio_card_write_control(card, &card->controls[index],
                blit_audio_raw_for_percent(volume,
                    card->controls[index].minimum,
                    card->controls[index].maximum))) {
            config_problem(problem, 500, "Internal Server Error",
                           "audio_control_write_failed",
                           "The card refused the write.");
            return 0;
        }
        changed = 1;
    }
    if (mute_requested) {
        int index = audio_card_resolve(card, "Switch");
        if (index < 0) {
            config_problem(problem, 422, "Unprocessable Entity",
                           "audio_control_ambiguous",
                           "This card has no single playback switch to mean: name the element under controls instead.");
            return 0;
        }
        if (!card->controls[index].writable) {
            config_problem(problem, 422, "Unprocessable Entity",
                           "audio_control_read_only",
                           "The card reports its playback switch as read-only.");
            return 0;
        }
        /* The switch is on when audible, so mute is its inverse. */
        if (!audio_card_write_control(card, &card->controls[index],
                                      mute ? 0 : 1)) {
            config_problem(problem, 500, "Internal Server Error",
                           "audio_control_write_failed",
                           "The card refused the write.");
            return 0;
        }
        changed = 1;
    }
    controls_cursor = json_key_cursor(configuration, "controls");
    if (controls_cursor != NULL) {
        char key[BLIT_AUDIO_CONTROL_NAME_CAPACITY];
        char value[64];
        const char *cursor;
        if (!json_object_slice(controls_cursor, controls, sizeof(controls))) {
            config_problem(problem, 400, "Bad Request",
                           "invalid_audio_controls",
                           "controls must be a JSON object of element name to value.");
            return 0;
        }
        cursor = controls;
        while (*cursor != '\0' && *cursor != '{')
            ++cursor;
        if (*cursor == '{')
            ++cursor;
        while ((cursor = json_next_member(cursor, key, sizeof(key), value,
                                          sizeof(value))) != NULL) {
            BlitAudioControl *element = audio_card_find_control(card, key);
            char *end = NULL;
            long raw;
            if (element == NULL) {
                char detail[256];
                snprintf(detail, sizeof(detail),
                         "This card has no control named \"%s\". The names it "
                         "does have are in its controls list.", key);
                config_problem(problem, 404, "Not Found",
                               "audio_control_not_found", detail);
                return 0;
            }
            if (!element->writable) {
                char detail[256];
                snprintf(detail, sizeof(detail),
                         "The card reports \"%s\" as read-only.", key);
                config_problem(problem, 422, "Unprocessable Entity",
                               "audio_control_read_only", detail);
                return 0;
            }
            raw = strtol(value, &end, 10);
            if (end == value || (end != NULL && *end != '\0')) {
                config_problem(problem, 400, "Bad Request",
                               "invalid_audio_controls",
                               "a control value is the element's own raw integer, not a percentage: its range is in the controls list.");
                return 0;
            }
            if (raw < element->minimum || raw > element->maximum) {
                char detail[256];
                snprintf(detail, sizeof(detail),
                         "\"%s\" takes a value from %d through %d.", key,
                         element->minimum, element->maximum);
                config_problem(problem, 400, "Bad Request",
                               "invalid_audio_controls", detail);
                return 0;
            }
            if (!audio_card_write_control(card, element, (int)raw)) {
                config_problem(problem, 500, "Internal Server Error",
                               "audio_control_write_failed",
                               "The card refused the write.");
                return 0;
            }
            changed = 1;
        }
    }
    if (changed) {
        ++card->revision;
        ++runtime->audio_cards_revision;
    }
    return 1;
}

/* The audio counterpart, separated for the same reason (ADR 0067): a stored
   default must be validated by the code a PATCH goes through, not by a second
   reader of the same property. */
static int apply_audio_device_configuration(BlitRuntime *runtime,
                                            BlitAudioDevice *audio,
                                            const char *configuration,
                                            BlitConfigProblem *problem)
{
    char scalars[512];
    const char *rejected;
    int make_default = 0;
    int default_requested;
    int changed = 0;
    int i;

    if (!json_object_scalars(configuration, scalars, sizeof(scalars))) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration",
                       "A device configuration must be a JSON object of "
                       "properties.");
        return 0;
    }
    rejected = audio_device_rejected_property(configuration);
    if (rejected != NULL) {
        char detail[256];
        snprintf(detail, sizeof(detail),
                 "An audio device configuration carries \"%s\", which is "
                 "not a writable property. Writable: default.", rejected);
        config_problem(problem, 400, "Bad Request", "invalid_device_property",
                       detail);
        return 0;
    }
    default_requested = json_bool(scalars, "default", &make_default);
    if (json_key_cursor(scalars, "default") != NULL && !default_requested) {
        config_problem(problem, 400, "Bad Request",
                       "invalid_device_configuration",
                       "default must be a JSON boolean.");
        return 0;
    }
    if (default_requested && make_default != audio->is_default) {
        if (make_default) {
            /* One default per direction: choosing an output is choosing
               between outputs, so the others give it up. */
            for (i = 0; i < BLIT_MAX_AUDIO_DEVICES; ++i) {
                BlitAudioDevice *other = &runtime->audio_devices[i];
                if (other->used && other != audio && other->is_default &&
                    other->playback == audio->playback) {
                    other->is_default = 0;
                    ++other->revision;
                }
            }
        }
        audio->is_default = make_default;
        changed = 1;
    }
    if (changed) {
        ++audio->revision;
        ++runtime->audio_devices_revision;
    }
    return 1;
}

#endif
