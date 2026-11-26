#include <flux/core.h>
#include <flux/idset.h>
//#include <flux/core/kvs.h>
#include <jansson.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>

#define DRAIN 1
#define UNDRAIN 0

// Structure to hold a list of scheduler modules
typedef struct {
    char **names;
    size_t count;
} scheduler_list_t;

typedef struct {
    char *key;          // property name e.g., "8g40gbx1"
    int mig_flag;       // 0 or 1 
    char *gi_option;    // argument for nvidia-smi mig -cgi
    char *ci_option;    // argument for nvidia-smi mig -cci
    char *gpu_idset;    // gpu idset assigned to the rank e.g., "0-6"
} mig_config_entry_t;

static char *g_json_path = NULL;
static mig_config_entry_t *g_entries = NULL;
static size_t g_entry_count = 0;


// Search the property of a given rank in the resorce tree
char *find_property_for_rank(json_t *root, int target_rank) {
    json_t *execution = json_object_get(root, "execution");
    if (!execution || !json_is_object(execution)) return NULL;

    json_t *props = json_object_get(execution, "properties");
    if (!props || !json_is_object(props)) return NULL;

    const char *key;
    json_t *value;
    json_object_foreach(props, key, value) {
        if (json_is_string(value)) {
            const char *idset_str = json_string_value(value);
            struct idset *set = idset_decode(idset_str);
            if (set) {
                int found = idset_test(set, target_rank);
                idset_destroy(set);
                if (found) {
                    return strdup(key);
                }
            }
        }
    }
    return NULL;
}


// Remove the given rank from the current property and assign it to the target property
void reassign_rank_property(flux_t *h, json_t *root, int target_rank, const char *target_property)
{
    json_t *execution = json_object_get(root, "execution");
    if (!execution || !json_is_object(execution)) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] reassign_rank_property: 'execution' object not found in resource.R!");
        return;
    }

    json_t *props = json_object_get(execution, "properties");
    if (!props || !json_is_object(props)) {
        props = json_object();
        json_object_set_new(execution, "properties", props);
    }

    char *source_prop = find_property_for_rank(root, target_rank);
    if (!source_prop) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] reassign_rank_property: Rank %d does not belong to any property mapping.",
                 target_rank);
        return; 
    }

    // Remove target_rank from source property using idset_clear
    json_t *source_val = json_object_get(props, source_prop);
    if (json_is_string(source_val)) {
        struct idset *src_set = idset_decode(json_string_value(source_val));
        if (src_set) {
            idset_clear(src_set, target_rank);
            
            // Encode back to string using 0 flags
            char *encoded = idset_encode(src_set, 0); 
            if (!encoded || strlen(encoded) == 0) {
                json_object_del(props, source_prop);
            } else {
                json_object_set_new(props, source_prop, json_string(encoded));
            }
            free(encoded);
            idset_destroy(src_set);
        }
    }
    free(source_prop);

    // Add target_rank to destination property using idset_set
    json_t *target_val = json_object_get(props, target_property);
    const char *curr_target_str = json_is_string(target_val) ? json_string_value(target_val) : NULL;
    
    struct idset *tgt_set = curr_target_str ? idset_decode(curr_target_str) : idset_create(32, 0);
    if (tgt_set) {
        idset_set(tgt_set, target_rank);
        
        char *encoded = idset_encode(tgt_set, 0);
        if (encoded) {
            json_object_set_new(props, target_property, json_string(encoded));
            free(encoded);
        }
        idset_destroy(tgt_set);
    }
}


// GPU resource idset for a rank depends on the partitioning setup (e.g., "0" for w/o MIG, "0-6" w/ MIG)
// Thus, it needs to be modified accordingly depending on the target property (e.g., "0" => "0-6" for rank 0) 
void reassign_gpu_idset(flux_t *h, json_t *root, int target_rank, const char *target_property) {
    json_t *execution = json_object_get(root, "execution");
    json_t *r_lite = json_object_get(execution, "R_lite");

    if (!json_is_array(r_lite)) return;

    int prop_idx = g_entry_count;
    for (int i = 0; i < g_entry_count; i++) {
        if(strcmp(g_entries[i].key, target_property) == 0) {
            prop_idx = i;
            break; 
        }
    }
    if (prop_idx == g_entry_count) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] reassign_gpu_idset: Target property %s unregistered in the config file",
                 target_property);
        return;
    }

    size_t index;
    json_t *node;
    char rank_str[32];
    snprintf(rank_str, sizeof(rank_str), "%d", target_rank);

    json_array_foreach(r_lite, index, node) {
        json_t *rank_j = json_object_get(node, "rank");
        if (!json_is_string(rank_j)) continue;

        // Check if this R_lite entry covers our target rank
        // (Handles single ranks like "2" or ranges like "0-3")
        const char *rank_val = json_string_value(rank_j);
        if (atoi(rank_val) == target_rank) { // Simple match or parse idset as needed
            json_t *children = json_object_get(node, "children");
            if (!children) {
                children = json_object();
                json_object_set_new(node, "children", children);
            }

            json_object_set_new(children, "gpu", json_string(g_entries[prop_idx].gpu_idset));
            break;
        }
    }
}


// Update the resource set in the KVS (we may skip this function)
int commit_resource_tree_to_kvs(flux_t *h, json_t *root) {
    // Serialize the modified Jansson root tree into a compact string representation
    char *updated_R_str = json_dumps(root, JSON_COMPACT);
    if (!updated_R_str) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] commit_resource_tree_to_kvs: Failed to serialize resource tree to JSON string.");
        return -1;
    }

    // Create a KVS transaction container
    flux_kvs_txn_t *txn = flux_kvs_txn_create();
    if (!txn) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] commit_resource_tree_to_kvs: Failed to create KVS transaction.");
        free(updated_R_str);
        return -1;
    }

    // Queue the put operation for the "resource.R" key
    if (flux_kvs_txn_put(txn, 0, "resource.R", updated_R_str) < 0) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] commit_resource_tree_to_kvs: Failed to queue KVS put for resource.R.");
        flux_kvs_txn_destroy(txn);
        free(updated_R_str);
        return -1;
    }

    // Commit the transaction asynchronously (passing NULL namespace and 0 flags)
    flux_future_t *f = flux_kvs_commit(h, NULL, 0, txn);
    if (!f) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] commit_resource_tree_to_kvs: Failed to initiate KVS commit for resource.R.");
        flux_kvs_txn_destroy(txn);
        free(updated_R_str);
        return -1;
    }

    // Block synchronously until the future completes and check for errors
    if (flux_future_get(f, NULL) < 0) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] commit_resource_tree_to_kvs: KVS commit failed: %s", strerror(errno));
        flux_future_destroy(f);
        flux_kvs_txn_destroy(txn);
        free(updated_R_str);
        return -1;
    }

    // Clean up handles and buffers safely
    flux_future_destroy(f);
    flux_kvs_txn_destroy(txn);
    free(updated_R_str);

    flux_log(h, LOG_INFO, "[mig-broker-mod] Successfully updated resource.R in KVS with new MIG properties.");
    return 0;
}


// Detect All modules containing "sched" in their name or service
// They are removed and restarted to reload the resorce set in the resource module 
scheduler_list_t *detect_all_schedulers(flux_t *h)
{
    flux_future_t *f = flux_rpc(h, "module.list", NULL, FLUX_NODEID_ANY, 0);
    if (!f) return NULL;

    json_t *mods = NULL;
    if (flux_rpc_get_unpack(f, "{s:o}", "mods", &mods) < 0 || !json_is_array(mods)) {
        flux_future_destroy(f);
        return NULL;
    }

    scheduler_list_t *list = malloc(sizeof(scheduler_list_t));
    list->count = 0;
    list->names = NULL;

    size_t index;
    json_t *mod_obj;
    json_array_foreach(mods, index, mod_obj) {
        const char *name = NULL;
        const char *service = NULL;

        json_t *name_j = json_object_get(mod_obj, "name");
        if (json_is_string(name_j)) name = json_string_value(name_j);

        json_t *serv_j = json_object_get(mod_obj, "service");
        if (!serv_j) serv_j = json_object_get(mod_obj, "services");
        if (json_is_string(serv_j)) service = json_string_value(serv_j);

        // Check if this module is part of the scheduler stack
        if ((name && strstr(name, "sched") != NULL) || 
            (service && strstr(service, "sched") != NULL)) {
            if (name) {
                list->names = realloc(list->names, (list->count + 1) * sizeof(char *));
                list->names[list->count++] = strdup(name);
            }
        }
    }

    flux_future_destroy(f);
    return list;
}


// Send the reload request to the resource module. Currently, commandline interface is used (flux resource reload) 
int send_reload_request(flux_t *h, json_t *root_json)
{
    flux_future_t *f = NULL;
    char path[] = "/tmp/flux_mig_XXXXXX";
    int fd = -1;
    FILE *fp = NULL;
    int ret = -1;

    // Create a unique temp file
    fd = mkstemp(path);
    if (fd < 0) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] send_reload_request: Failed to create secure temporary file.");
        goto cleanup;
    }

    // Explicitly lock down permissions to owner-only (read/write: 0600)
    if (fchmod(fd, S_IRUSR | S_IWUSR) < 0) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] send_reload_request: Failed to set secure file permissions.");
        close(fd);
        goto cleanup;
    }

    // Wrap file descriptor into a standard stream
    fp = fdopen(fd, "w");
    if (!fp) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] send_reload_request: Failed to open file descriptor stream.");
        close(fd);
        goto cleanup;
    }

    // Serialize and write JSON topology
    char *json_str = json_dumps(root_json, JSON_COMPACT);
    if (!json_str) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] send_reload_request: Failed to serialize JSON topology.");
        fclose(fp);
        goto cleanup;
    }

    fputs(json_str, fp);
    fclose(fp); // Closes underlying fd as well
    free(json_str);
    fp = NULL;

    // Execute 'flux resource reload' using the secure path
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "flux resource reload -f %s", path);
    flux_log(h, LOG_INFO, "[mig-broker-mod] send_reload_request: Executing flux resource reload...");
    if (system(cmd) != 0) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] send_reload_request: 'flux resource reload' returned an exception.");
        goto cleanup;
    }

    ret = 0;
cleanup:
    if (path[0] != '\0') {
        unlink(path);
    }

    return ret;
}


// Updating the KVS is not sufficient, and the updated resource set need to be reloaded by the resource module.
int commit_resource_reload(flux_t *h, json_t *root_json) {

    // First, stop all the schedulers that keep holding the resource module
    scheduler_list_t *scheds = detect_all_schedulers(h); 

    if (!scheds || scheds->count == 0) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] commit_resource_reload: No scheduler modules detected.");
        if (scheds) free(scheds);
        return -1;
    }

    flux_log(h, LOG_INFO, "[mig-broker-mod] commit_resource_reload: Found %zu scheduler component(s) to restart.",
             scheds->count);

    // Unloading procedure
    for (size_t i = 0; i < scheds->count; i++) {
        flux_log(h, LOG_INFO, "[mig-broker-mod] commit_resource_reload: Unloading scheduler component: %s", scheds->names[i]);
        flux_future_t *f = flux_rpc_pack(h, "module.remove", FLUX_NODEID_ANY, 0, "{s:s}", "name", scheds->names[i]);
        if (f) {
            flux_future_get(f, NULL);
            flux_future_destroy(f);
        }
    }

    // Send reload request to the resource module
    if (send_reload_request(h, root_json) == 0)
        flux_log(h, LOG_INFO,
                 "[mig-broker-mod] commit_resource_reload: Successfully triggered resource reload; scheduler inventory updated.");


    // Reload all scheduler modules back in the same order
    for (size_t i = 0; i < scheds->count; i++) {
        flux_log(h, LOG_INFO, "[mig-broker-mod] commit_resource_reload: Reloading scheduler component: %s", scheds->names[i]);
        //flux_future_t *f = flux_rpc_pack(h, "module.load", FLUX_NODEID_ANY, 0, "{s:s}", "path", scheds->names[i]);

        flux_future_t *f = flux_rpc_pack(h, "module.load", FLUX_NODEID_ANY, 0, "{s:s,s:o}", 
                                            "path", scheds->names[i], "args", json_array());

        if (f) {
            flux_future_get(f, NULL);
            flux_future_destroy(f);
        }
    }

 
    for (size_t i = 0; i < scheds->count; i++) {
        free(scheds->names[i]);
    }
    free(scheds->names);
    free(scheds);

    flux_log(h, LOG_INFO, "[mig-broker-mod] All scheduler components successfully restarted.");

    return 0;
}



int update_resource_set(flux_t *h, int target_rank, const char *target_property)
{
    int rc = -1;
    char *current_R_str = NULL;
    json_t *root = NULL;
    json_error_t jerr;
    char temp_template[] = "/tmp/flux_mig_reload_XXXXXX";
    int fd = -1;
    FILE *fp = NULL;

    flux_log(h, LOG_INFO, "[mig-broker-mod] update_resource_set: Fetching current resource set (R) from KVS...\n");

    // Initiate the KVS lookup
    flux_future_t *f = flux_kvs_lookup(h, NULL, 0, "resource.R");
    if (!f) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] update_resource_set: Failed to initiate KVS lookup for resource.R: %s\n",
                 strerror(errno));
        goto cleanup;
    }

    // Retrieve the raw string directly from the future
    const char *raw_R_str = NULL;
    if (flux_kvs_lookup_get(f, &raw_R_str) < 0 || !raw_R_str) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] update_resource_set: Failed to get resource.R string from KVS future: %s\n",
                 strerror(errno));
        flux_future_destroy(f);
        goto cleanup;
    }

    current_R_str = strdup(raw_R_str);
    flux_future_destroy(f);
    f = NULL;

    if (!current_R_str) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] update_resource_set: Out of memory duplicating resource.R string\n");
        goto cleanup;
    }


    // Load the JSON string into a Jansson json_t object
    root = json_loads(current_R_str, 0, &jerr);
    if (!root) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] update_resource_set: Failed to parse RFC 20 JSON at line %d: %s\n",
                 jerr.line, jerr.text);
        goto cleanup;
    }

    flux_log(h, LOG_INFO, "[mig-broker-mod] update_resource_set: Reassign rank property.\n");
    reassign_rank_property(h, root, target_rank, target_property);

    flux_log(h, LOG_INFO, "[mig-broker-mod] update_resource_set: Reassign gpu idset.\n");
    reassign_gpu_idset(h, root, target_rank, target_property);

    flux_log(h, LOG_INFO, "[mig-broker-mod] update_resource_set: Commit resource tree.\n");
    commit_resource_tree_to_kvs(h, root);

    flux_log(h, LOG_INFO, "[mig-broker-mod] update_resource_set: Reload resource set.\n");
    commit_resource_reload(h, root);


cleanup:
    // Cleanup resources and securely remove the temporary file
    if (fp) fclose(fp);
    if (temp_template[0] != '\0') {
        unlink(temp_template); // Immediately clean up the file system trace
    }
    if (root) json_decref(root);
    free(current_R_str);

    return rc;
}


// Send out a drain or undrain request
static void trigger_drain_or_undrain(flux_t *h, int self_rank, int control_flag)
{
    const char *flux_uri = flux_attr_get(h, "local-uri");
    int pipefd[2];
    const char *op_name;
    if (control_flag == DRAIN)
        op_name = "drain";
    else
        op_name = "undrain";

    if (pipe(pipefd) < 0) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] trigger_drain_or_undrain: Failed to create pipe: %s", strerror(errno));
        return;
    }

    pid_t pid = fork();
    if (pid < 0) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] trigger_drain_or_undrain: Failed to fork process for self-%s: %s",
                 op_name, strerror(errno));
        close(pipefd[0]);
        close(pipefd[1]);
        return;
    }
    
    if (pid == 0) {
        // Child process
        close(pipefd[0]); 
        dup2(pipefd[1], STDERR_FILENO);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);

        if (flux_uri) {
            setenv("FLUX_URI", flux_uri, 1);
        } else {
            setenv("FLUX_URI", "local://", 1);
        }

        char rank_str[16];
        snprintf(rank_str, sizeof(rank_str), "%d", self_rank);

        execlp("flux", "flux", "resource", op_name, "--force", rank_str, 
               "Automatically drained by broker signal module", NULL);
        
        _exit(127);
    } else {
        // Parent process: read error output from the child
        close(pipefd[1]); // Close write end

        char buffer[256];
        ssize_t n;
        while ((n = read(pipefd[0], buffer, sizeof(buffer) - 1)) > 0) {
            buffer[n] = '\0';
            // Strip trailing newline if present
            if (n > 0 && buffer[n - 1] == '\n') buffer[n - 1] = '\0';
            flux_log(h, LOG_ERR, ">>> [mig-broker-mod] trigger_drain_or_undrain: Flux resource %s output: %s",
                     op_name, buffer);
        }
        close(pipefd[0]);

        int status;
        waitpid(pid, &status, 0);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            flux_log(h, LOG_INFO, "[mig-broker-mod] trigger_drain_or_undrain: Successfully executed self-%s for rank %d",
                     op_name, self_rank);
        } else {
            flux_log(h, LOG_ERR, ">>> [mig-broker-mod] trigger_drain_or_undrain: Self-%s command failed with exit status %d",
                     op_name, WEXITSTATUS(status));
        }
    }
}


// Execute MIG repartitioning here
int apply_mig_repartitioning(flux_t *h, int target_rank, const char *target_property) {
    const char *flux_uri = flux_attr_get(h, "local-uri");

    int idx = g_entry_count;
    for (int i = 0; i < g_entry_count; i++) {
        if(strcmp(g_entries[i].key, target_property) == 0) {
            idx = i;
            break; 
        }
    }
    if (idx == g_entry_count) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] apply_mig_repartitioning: Target property %s unregistered in the config file",
                 target_property);
        return -1;
    }

    if (flux_uri) setenv("FLUX_URI", flux_uri, 1);

    // Execute mig repartitioning. 
    char cmd[2048];

    if (g_entries[idx].mig_flag == 0) {
        snprintf(cmd, sizeof(cmd), "nvidia-smi -mig 0 1> /dev/null");
    } else if (g_entries[idx].mig_flag == 1) {
        snprintf(cmd, sizeof(cmd), 
                 "nvidia-smi -mig 0 1> /dev/null && nvidia-smi -mig 1 1> /dev/null && nvidia-smi mig -cgi %s 1> /dev/null && nvidia-smi mig -cci %s 1> /dev/null",
                 g_entries[idx].gi_option, g_entries[idx].ci_option);
                 //"nvidia-smi -mig 0 && nvidia-smi -mig 1 && nvidia-smi mig -cgi %s && nvidia-smi mig -cci %s",

    } else {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] apply_mig_repartitioning: The mig_flag field in the config file must be 0 or 1.");    
        return -1;
    }
    
    if (system(cmd) != 0) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] apply_mig_repartitioning: Failed to execute MIG repartitioning chain.");
        return -1;
    }

    return 0;
}


// Call back function to handle every repartitioning request
static void service_cb(flux_t *h, flux_msg_handler_t *mh, const flux_msg_t *msg, void *arg)
{
    const char *source_property = NULL;
    const char *target_property = NULL;
    const char *topic = NULL;

    // Inspect the message to obtain the new node property
    flux_request_unpack(msg, &topic, "{s:s}", "target_property", &target_property);
    if (target_property == NULL || topic == NULL) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] service_cb: Failed to decode the MIG target property!\n");
        return;
    }

    // Query the current broker's rank ID
    int self_rank = -1;
    if (flux_get_rank(h, &self_rank) < 0) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] service_cb: Failed to determine local broker rank\n");
        return;
    }

    flux_log(h, LOG_INFO, "[mig-broker-mod] service_cb: Rank %d: Starting MIG repartitioning workflow for property: %s\n",
             self_rank, target_property);

    // Drain this node
    trigger_drain_or_undrain(h, self_rank, DRAIN);

    // Apply MIG repartitioning for the given target_property 
    if (apply_mig_repartitioning(h, self_rank, target_property) == 0) {
        // Update resource topology in KVS and resource module
        update_resource_set(h, self_rank, target_property);
    }

    // Undrain once the resource topology modification confirmed
    trigger_drain_or_undrain(h, self_rank, UNDRAIN);

    flux_log(h, LOG_INFO, "[mig-broker-mod] service_cb: Rank %d: Successfully completed MIG property update and undrained.\n",
             self_rank);

}


/*
static void shutdown_cb(flux_t *h, flux_msg_handler_t *mh, const flux_msg_t *msg, void *arg)
{
    flux_reactor_t *reactor = flux_get_reactor(h);
    flux_reactor_stop(reactor);
    flux_respond(h, msg, NULL);
}
*/

static const struct flux_msg_handler_spec hspecs[] = {
    { FLUX_MSGTYPE_REQUEST, "mig-broker-mod.signal", service_cb, 0 },
    //{ FLUX_MSGTYPE_REQUEST, "mig-broker-mod.shutdown", shutdown_cb, 0 },
    FLUX_MSGHANDLER_TABLE_END
};


// Retrieve the cluster setup from the .json configuration file
static int parse_mig_config_file(flux_t *h) 
{
    if (!g_json_path) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] parse_mig_config_file: g_json_path is not set.\n");
        return -1;
    }

    json_error_t error;
    json_t *root = json_load_file(g_json_path, 0, &error);
    if (!root) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] parse_mig_config_file: Failed to load JSON config from %s: %s (line %d)\n",
                 g_json_path, error.text, error.line);
        return -1;
    }

    // Get the "execution" container object
    json_t *exec_obj = json_object_get(root, "execution");
    if (!exec_obj || !json_is_object(exec_obj)) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] parse_mig_config_file: Missing or invalid 'execution' object in JSON file.\n");
        json_decref(root);
        return -1;
    }

    // Extract properties and options from inside "execution"
    json_t *properties = json_object_get(exec_obj, "properties");
    json_t *mig_flags  = json_object_get(exec_obj, "mig_flags");
    json_t *gi_options = json_object_get(exec_obj, "gi_options");
    json_t *ci_options = json_object_get(exec_obj, "ci_options");
    json_t *gpu_idsets = json_object_get(exec_obj, "gpu_idsets");

    if (!properties || !json_is_object(properties)) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] parse_mig_config_file: Missing or invalid 'properties' object in JSON file.\n");
        json_decref(root);
        return -1;
    }

    size_t count = json_object_size(properties);
    g_entries = calloc(count, sizeof(mig_config_entry_t));
    if (!g_entries) {
        json_decref(root);
        return -1;
    }

    const char *key;
    json_t *val;
    size_t index = 0;

    json_object_foreach(properties, key, val) {
        if (!json_is_string(val)) continue;

        g_entries[index].key = strdup(key);

        // Parse mig_flag
        json_t *flag_node = mig_flags ? json_object_get(mig_flags, key) : NULL;
        if (flag_node) {
            if (json_is_integer(flag_node)) {
                g_entries[index].mig_flag = (int)json_integer_value(flag_node);
            } else if (json_is_string(flag_node)) {
                g_entries[index].mig_flag = atoi(json_string_value(flag_node));
            }
        } else {
            g_entries[index].mig_flag = 0;
        }

        // Parse gi_option (-cgi)
        json_t *gi_node = gi_options ? json_object_get(gi_options, key) : NULL;
        if (gi_node && json_is_string(gi_node)) {
            g_entries[index].gi_option = strdup(json_string_value(gi_node));
        } else {
            g_entries[index].gi_option = strdup("");
        }

        // Parse ci_option (-cci)
        json_t *ci_node = ci_options ? json_object_get(ci_options, key) : NULL;
        if (ci_node && json_is_string(ci_node)) {
            g_entries[index].ci_option = strdup(json_string_value(ci_node));
        } else {
            g_entries[index].ci_option = strdup("");
        }

        // Parse gpu_idset (e.g., "0-6")
        json_t *gidset_node = gpu_idsets ? json_object_get(gpu_idsets, key) : NULL;
        if (gidset_node && json_is_string(gidset_node)) {
            g_entries[index].gpu_idset = strdup(json_string_value(gidset_node));
        } else {
            g_entries[index].gpu_idset = strdup("");
        }

        index++;
    }

    json_decref(root);
    g_entry_count = index;
    return 0;
}


int mod_main(flux_t *h, int argc, char **argv)
{
    // Expecting the JSON path as the first argument
    if (argc >= 1) {
        g_json_path = argv[0];
    } else {
        g_json_path = "./resource.json";
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] Warning: No config path supplied. Defaulting to: %s\n", g_json_path);
    }
    flux_log(h, LOG_INFO, "[mig-broker-mod] Using configuration file: %s\n", g_json_path);

    // Initialize global variables
    if (parse_mig_config_file(h) != 0) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] Failed to parse MIG configuration.\n");
        free(g_json_path);
        return -1;
    }

    // Setup handlers
    flux_msg_handler_t **mh = NULL;

    if (flux_msg_handler_addvec(h, hspecs, NULL, &mh) < 0) {
        flux_log(h, LOG_ERR, ">>> [mig-broker-mod] Failed to add message handlers.\n");
        return -1;
    }

    flux_module_set_running(h);

    flux_log(h, LOG_INFO, "[mig-broker-mod] Broker module listening for 'mig-broker-mod.*'...\n");

    if (flux_reactor_run(flux_get_reactor(h), 0) < 0) {
        flux_msg_handler_delvec(mh);
        return -1;
    }

    flux_msg_handler_delvec(mh);

    return 0;
}
