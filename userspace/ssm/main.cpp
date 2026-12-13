#include "service_manager.hpp"

#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "unistd.h"

using namespace DrakOS::SSM;

namespace {
constexpr size_t ConfigCapacity = 8192;
static ServiceRegistry s_registry;
static StartupPlan s_plan;
static char s_config[ConfigCapacity];
static bool s_shutting_down = false;

static bool equal(const char* left, const char* right) {
    return left && right && strcmp(left, right) == 0;
}

static void append(char* output, size_t capacity, size_t& used, const char* text) {
    if (!text) return;
    while (*text && used + 1 < capacity) output[used++] = *text++;
    output[used] = 0;
}

static void append_number(char* output, size_t capacity, size_t& used, int64_t value) {
    char digits[24];
    size_t count = 0;
    uint64_t magnitude;
    if (value < 0) {
        append(output, capacity, used, "-");
        magnitude = static_cast<uint64_t>(-(value + 1)) + 1;
    } else magnitude = static_cast<uint64_t>(value);
    do { digits[count++] = static_cast<char>('0' + magnitude % 10); magnitude /= 10; }
    while (magnitude && count < sizeof(digits));
    while (count && used + 1 < capacity) output[used++] = digits[--count];
    output[used] = 0;
}

static void log_line(const char* text) {
    puts(text);
}

static void log_service_status(const char* event, const ServiceRecord& service,
                               int32_t status) {
    char line[192] = {};
    size_t used = 0;
    append(line, sizeof(line), used, event);
    append(line, sizeof(line), used, " id=");
    append(line, sizeof(line), used, service.definition.id);
    append(line, sizeof(line), used, " status=");
    append_number(line, sizeof(line), used, status);
    log_line(line);
}

static bool load_text_file(const char* path, char* output, size_t capacity,
                           size_t& length) {
    length = 0;
    int fd = open(path, 0);
    if (fd < 0) return false;
    while (length + 1 < capacity) {
        ssize_t amount = read(fd, output + length, capacity - length - 1);
        if (amount < 0) { close(fd); return false; }
        if (!amount) break;
        length += static_cast<size_t>(amount);
    }
    char extra;
    ssize_t overflow = read(fd, &extra, 1);
    close(fd);
    if (overflow != 0) return false;
    output[length] = 0;
    return length != 0;
}

static int find_service_by_pid(uint64_t pid) {
    for (uint32_t i = 0; i < s_registry.count; ++i)
        if (s_registry.services[i].process_id == pid) return static_cast<int>(i);
    return -1;
}

static uint32_t active_services() {
    uint32_t active = 0;
    for (uint32_t i = 0; i < s_registry.count; ++i)
        if (s_registry.services[i].process_id) ++active;
    return active;
}

static bool executable_exists(const ServiceDefinition& definition) {
    int fd = open(definition.executable, 0);
    if (fd < 0) return false;
    close(fd);
    return true;
}

static int64_t launch_service(ServiceRecord& service) {
    const ServiceDefinition& definition = service.definition;
    const char* argv[MaxArguments + 2] = {};
    argv[0] = definition.executable;
    for (uint32_t i = 0; i < definition.argument_count; ++i)
        argv[i + 1] = definition.arguments[i];
    const char* envp[MaxEnvironment + 1] = {};
    for (uint32_t i = 0; i < definition.environment_count; ++i)
        envp[i] = definition.environment[i];
    return spawn(definition.executable, argv, envp);
}

static bool start_service(ServiceRecord& service) {
    if (!transition(&service, ServiceState::Starting)) return false;
    log_line("SSM_START");
    int64_t pid = launch_service(service);
    if (pid < 0) {
        service.process_id = 0;
        service.exit_status = static_cast<int32_t>(pid);
        transition(&service, ServiceState::Failed);
        log_service_status("SSM_SPAWN_FAILED", service, static_cast<int32_t>(pid));
        return false;
    }
    service.process_id = static_cast<uint64_t>(pid);
    return transition(&service, ServiceState::Running);
}

static void shutdown_services() {
    if (s_shutting_down) return;
    s_shutting_down = true;
    log_line("SSM_SHUTDOWN_BEGIN");
    for (uint32_t position = s_plan.count; position > 0; --position) {
        ServiceRecord& service = s_registry.services[s_plan.service_indices[position - 1]];
        if (!service.process_id || service.state != ServiceState::Running) continue;
        uint64_t pid = service.process_id;
        if (!transition(&service, ServiceState::Stopping)) continue;
        (void)terminate(static_cast<int64_t>(pid), 0);
        int32_t status = 0;
        int64_t reaped = waitpid(static_cast<int64_t>(pid), &status);
        service.process_id = 0;
        service.exit_status = reaped == static_cast<int64_t>(pid) ? status : -1;
        if (service.state == ServiceState::Stopping)
            transition(&service, ServiceState::Stopped);
        log_service_status("SSM_STOP", service, service.exit_status);
    }
    log_line("SSM_SHUTDOWN_DONE");
}

static bool restart_service(ServiceRecord& service) {
    ++service.restart_count;
    uint32_t delay = restart_delay_ms(&service.definition, service.restart_count);
    char line[128] = {};
    size_t used = 0;
    append(line, sizeof(line), used, "SSM_RESTART id=");
    append(line, sizeof(line), used, service.definition.id);
    append(line, sizeof(line), used, " attempt=");
    append_number(line, sizeof(line), used, service.restart_count);
    log_line(line);
    if (delay) usleep(delay * 1000);
    if (!transition(&service, ServiceState::Starting)) return false;
    int64_t pid = launch_service(service);
    if (pid < 0) {
        service.exit_status = static_cast<int32_t>(pid);
        transition(&service, ServiceState::Failed);
        log_service_status("SSM_RESTART_FAILED", service, service.exit_status);
        return false;
    }
    service.process_id = static_cast<uint64_t>(pid);
    return transition(&service, ServiceState::Running);
}

static bool run_runtime(bool shutdown_test) {
    bool required_failure = false;
    for (uint32_t position = 0; position < s_plan.count; ++position) {
        ServiceRecord& service = s_registry.services[s_plan.service_indices[position]];
        if (!executable_exists(service.definition)) {
            transition(&service, ServiceState::Failed);
            log_service_status("SSM_EXECUTABLE_MISSING", service, -2);
            if (!service.definition.optional_service) required_failure = true;
            continue;
        }
        DependencyStatus dependencies =
            required_dependencies_status(&s_registry, s_plan.service_indices[position]);
        if (dependencies == DependencyStatus::Waiting)
            transition(&service, ServiceState::WaitingForDependencies);
        if (dependencies != DependencyStatus::Ready) {
            if (service.state != ServiceState::WaitingForDependencies)
                transition(&service, ServiceState::WaitingForDependencies);
            transition(&service, ServiceState::Failed);
            log_service_status("SSM_DEPENDENCY_FAILED", service, -1);
            if (!service.definition.optional_service) required_failure = true;
            continue;
        }
        if (!start_service(service)) {
            if (!service.definition.optional_service) required_failure = true;
            continue;
        }
        log_service_status("SSM_RUNNING", service, 0);
    }

    if (required_failure) shutdown_services();
    bool shutdown_test_triggered = false;
    while (active_services()) {
        int32_t status = 0;
        int64_t pid = waitpid(-1, &status);
        if (pid <= 0) {
            log_line("SSM_WAIT_FAILED");
            shutdown_services();
            return false;
        }
        int index = find_service_by_pid(static_cast<uint64_t>(pid));
        if (index < 0) {
            log_line("SSM_UNKNOWN_CHILD_EXIT");
            continue;
        }
        ServiceRecord& service = s_registry.services[index];
        service.process_id = 0;
        service.exit_status = status;
        bool intentional = service.intentional_stop || s_shutting_down;
        if (service.state == ServiceState::Stopping)
            transition(&service, ServiceState::Stopped);
        else
            transition(&service, status == 0 ? ServiceState::Stopped : ServiceState::Failed);
        log_service_status("SSM_EXIT", service, status);

        bool should_restart = !intentional && !s_shutting_down &&
            restart_allowed(&service, status, false);
        if (should_restart && !restart_service(service) &&
            !service.definition.optional_service) {
            required_failure = true;
            shutdown_services();
        } else if (!should_restart && status != 0 &&
                   !service.definition.optional_service && !intentional) {
            required_failure = true;
            shutdown_services();
        }

        if (shutdown_test && !shutdown_test_triggered &&
            equal(service.definition.id, "retry") &&
            service.restart_count >= service.definition.restart_limit &&
            service.state != ServiceState::Running) {
            shutdown_test_triggered = true;
            shutdown_services();
        }
    }
    log_line("SSM_ALL_SERVICES_STOPPED");
    return !required_failure;
}
}

int main(int argc, char** argv, char**) {
    const char* config_path = argc > 1 ? argv[1] : "/sata/ssm.cfg";
    bool shutdown_test = argc > 2 && !strcmp(argv[2], "--self-test-shutdown");
    log_line("SSM_RING3_STARTED");

    size_t config_length = 0;
    if (!load_text_file(config_path, s_config, sizeof(s_config), config_length)) {
        log_line("SSM_CONFIG_ERROR");
        return 2;
    }
    ParseDiagnostic diagnostic{};
    if (!parse_config(s_config, config_length, &s_registry, &diagnostic)) {
        char line[96] = "SSM_CONFIG_INVALID line=";
        size_t used = strlen(line);
        append_number(line, sizeof(line), used, diagnostic.line);
        log_line(line);
        return 3;
    }
    if (build_startup_plan(&s_registry, &s_plan) != PlanError::None) {
        log_line("SSM_DEPENDENCY_PLAN_INVALID");
        return 4;
    }
    log_line("SSM_CONFIG_VALID");
    log_line("SSM_RUNTIME_READY");
    bool success = run_runtime(shutdown_test);
    return success ? 0 : 5;
}
