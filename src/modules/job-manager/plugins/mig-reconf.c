#include <flux/core.h>
#include <flux/jobtap.h>
#include <stdio.h>
#include <string.h>
#include <jansson.h>
#include <errno.h>
#include <flux/idset.h>
#include <stdbool.h>

#define COUNTER_THRESHOLD 1

#define MAX_TRACKED_QUEUES 64
#define STR_LEN 256


// Structure to hold queue info
typedef struct {
    char name[STR_LEN];
    char property[STR_LEN]; 
    char rank_idset[STR_LEN]; 
    int shortage_counter;
    int active_gpus; // # of GPUs that are currently occupied by running jobs
} queue_info_t;

// Array of queues
static queue_info_t queues[MAX_TRACKED_QUEUES];
static int track_count = 0;

// Bitmap array to hold busy ranks 
static bool *busy_ranks = NULL;
static int rank_count = 0;


// Retrieve the ranks associated with each queue from resource.R and store the info in queues[]. 
int update_queues_to_ranks_mapping(flux_t *h)
{
    const char *r_json_str = NULL;
    flux_future_t *f = flux_kvs_lookup(h, NULL, 0, "resource.R");
    
    if (!f || flux_kvs_lookup_get(f, &r_json_str) < 0) {
        if (f) flux_future_destroy(f);
        flux_log(h, LOG_ERR, ">>> [JOBTAP] update_queues_to_ranks_mapping: KVS lookup for 'resource.R' failed.\n");
        return -1; 
    }

    if (!r_json_str) {
        flux_future_destroy(f);
        flux_log(h, LOG_ERR, ">>> [JOBTAP] update_queues_to_ranks_mapping: KVS lookup returned an empty string for 'resource.R'.\n");
        return -1;
    }

    json_error_t err;
    json_t *root = json_loads(r_json_str, 0, &err);
    flux_future_destroy(f); 

    if (!root) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] update_queues_to_ranks_mapping: JSON parse failed at line %d: %s\n", err.line, err.text);
        return -1; 
    }

    // Navigate to execution block
    json_t *execution = json_object_get(root, "execution");
    if (!json_is_object(execution)) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] update_queues_to_ranks_mapping: RFC 20 'execution' block missing in resource.R!\n");
        json_decref(root);
        return -1;
    }

    // Check properties map
    json_t *properties; 
    json_t *prop_idset;

    for (int i = 0; i < track_count; i++) {
        properties = json_object_get(execution, "properties");
        prop_idset = json_object_get(properties, queues[i].property);

        if (!prop_idset || !json_is_string(prop_idset)) {
            flux_log(h, LOG_INFO, "[JOBTAP] update_queues_to_ranks_mapping: No rank is assigned to '%s'!\n",
                     queues[i].property);
            strcpy(queues[i].rank_idset, "");
        } else {
            strcpy(queues[i].rank_idset, json_string_value(prop_idset));
        }
        //flux_log(h, LOG_INFO, ">>> [JOBTAP] update_queues_to_ranks_mapping: queue_name: %s, rank_idset: %s\n", queues[i].name, queues[i].rank_idset);
    
    }
 
    json_decref(root);
    return 0; 

}


// Pick up one idle rank that does not belong to a given queue to move it to the queue.
static int search_idle_rank(flux_t *h, const char *queue_name) {
    // Update the queues to ranks mapping first
    update_queues_to_ranks_mapping(h);

    for (int i = 0; i < track_count; i++) {
        // Search ranks in the other queues
        if (strcmp(queues[i].name, queue_name) != 0) {
            struct idset *ranks = idset_decode(queues[i].rank_idset);
            if (!ranks) {
                flux_log(h, LOG_ERR, ">>> [JOBTAP] search_idle_rank: Failed to decode ranks: %s\n", queues[i].rank_idset);
                continue;
            }

            int rank;
            for (rank = idset_first(ranks); rank != IDSET_INVALID_ID; rank = idset_next(ranks, rank)) {
                // Choose the rank if it is not busy
                if(!busy_ranks[rank]) {
                    flux_log(h, LOG_INFO, "[JOBTAP] search_idle_rank: Found an idle rank: %d\n", rank);
                    return rank;
                }
            }
        
        } 
    }
 
    return -1;
}


// Recursive helper to traverse the resource graph and sum up counts for a given job.
static void parse_resource_node(json_t *res_obj, int multiplier, int *nodes, int *cores, int *gpus)
{
    if (!json_is_object(res_obj))
        return;

    json_t *type_j = json_object_get(res_obj, "type");
    json_t *count_j = json_object_get(res_obj, "count");

    const char *type_str = json_is_string(type_j) ? json_string_value(type_j) : "";
    int count = json_is_integer(count_j) ? (int)json_integer_value(count_j) : 1;

    // Accumulate multiplicative counts down the branch hierarchy
    int total_count = multiplier * count;

    if (strcmp(type_str, "node") == 0) {
        *nodes += total_count;
    } else if (strcmp(type_str, "core") == 0) {
        *cores += total_count;
    } else if (strcmp(type_str, "gpu") == 0) {
        *gpus += total_count;
    }

    // Traverse nested resources in the "with" clause recursively
    json_t *with_j = json_object_get(res_obj, "with");
    if (json_is_array(with_j)) {
        size_t index;
        json_t *child;
        json_array_foreach(with_j, index, child) {
            parse_resource_node(child, total_count, nodes, cores, gpus);
        }
    }
}


// Parser to obtain queue names and their corresponding properties during the initialization.
int parse_queue_names(flux_t *h)
{

    json_t *root = NULL;
    flux_future_t *f = flux_rpc_pack(h, "config.get", FLUX_NODEID_ANY, 0, "{s:s}", "path", "queues");

    // Unpack directly into a json_t * object
    if (!f || flux_rpc_get_unpack(f, "O", &root) < 0) {
        if (f) flux_future_destroy(f);
        
        // Fallback: If queues are not explicitly defined, default to anonymous queue
        flux_log(h, LOG_INFO, ">>> [JOBTAP] parse_queue_names: No explicit queues found in config, using default.\n");
        return -1;
    }
    flux_future_destroy(f);

    if (json_is_object(root)) {
        // Extract the nested [queues] section table
        json_t *queues_obj = json_object_get(root, "queues");
        
        if (json_is_object(queues_obj)) {
            const char *queue_name;
            json_t *queue_conf;
            
            // Iterate through the keys inside [queues]
            json_object_foreach(queues_obj, queue_name, queue_conf) {
                flux_log(h, LOG_INFO, ">>> [JOBTAP] parse_queue_names: Found queue name: %s\n", queue_name);
                strncpy(queues[track_count].name, queue_name, STR_LEN - 1); 
                queues[track_count].shortage_counter = 0;
                queues[track_count].active_gpus = 0;

                // Extract the 'requires' property array mapping for this queue
                json_t *requires_arr = json_object_get(queue_conf, "requires");
                if (json_is_array(requires_arr)) {
                    size_t idx;
                    json_t *prop_val;
                    json_array_foreach(requires_arr, idx, prop_val) {
                        if (json_is_string(prop_val)) {
                            flux_log(h, LOG_INFO, ">>> [JOBTAP]   -> requires property: %s\n", json_string_value(prop_val));
                            strncpy(queues[track_count].property, json_string_value(prop_val), STR_LEN - 1); 
                        }
                    }
                }
                track_count ++; 
            }
        }
    }

    json_decref(root);

    return 0;
}


// Retrieve all busy ranks and flag them all (called during the initialization)
static int seed_running_jobs(flux_t *h)
{

    flux_future_t *f = flux_rpc_pack(h, "job-list.list", FLUX_NODEID_ANY, 0,
                                     "{s:i s:[s] s:{s:[s]}}", "max_entries", 0, "attrs", "ranks",
                                     "constraint", "states", "run");

    if (!f) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] seed_ranning_jobs: RPC creation failed: %s\n", strerror(errno));
        return -1;
    }

    const char *response = NULL;

    if (flux_rpc_get(f, &response) < 0) {
        int saved_errno = errno;

        const char *msg = flux_future_has_error(f) ? flux_future_error_string(f) : NULL;

        flux_log(h, LOG_ERR, ">>> [JOBTAP] seed_ranning_jobs: RPC failed: errno=%d (%s), detail=%s\n",
                saved_errno, strerror(saved_errno), msg ? msg : "(no additional error information)");

        flux_future_destroy(f);
        return -1;
    }

    json_error_t error;
    json_t *root = json_loads(response, 0, &error);

    if (!root) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] seed_ranning_jobs: JSON error: %s\n", error.text);
        return -1;
    }

    json_t *jobs = json_object_get(root, "jobs");
    json_t *job;

    size_t index;


    json_array_foreach(jobs, index, job) {
        json_t *ranks_json = json_object_get(job, "ranks");

        if (!json_is_string(ranks_json))
            continue;

        const char *ranks_str = json_string_value(ranks_json);

        struct idset *ranks = idset_decode(ranks_str);
        if (!ranks) {
            flux_log(h, LOG_ERR, ">>> [JOBTAP] seed_ranning_jobs: Failed to decode ranks: %s\n", ranks_str);
            continue;
        }

        int rank;
        for (rank = idset_first(ranks); rank != IDSET_INVALID_ID; rank = idset_next(ranks, rank)) {
            busy_ranks[rank] = true;
            //flux_log(h, LOG_INFO, ">>> [JOBTAP] seed_ranning_jobs: Allocated rank: %d\n", rank);
        }

        idset_destroy(ranks);
    }

    return 0;
}


// Initialization procedure for the bitmap array (busy_ranks)
static int start_tracking_busy_ranks(flux_t *h)
{
    flux_future_t *f;
    const char *val_str = NULL;

    // Request the "size" attribute from the broker
    f = flux_rpc_pack(h, "attr.get", FLUX_NODEID_ANY, 0, "{s:s}", "name", "size");
    if (!f) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] start_tracking_busy_ranks: Failed to retrieve rank count from broker.\n");
        return -1;
    }

    // Get the response string payload
    if (flux_rpc_get(f, &val_str) < 0 || !val_str) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] start_tracking_busy_ranks: Failed to interpret rank count.\n");
        flux_future_destroy(f);
        return -1;
    }

    // Parse the JSON response
    json_error_t err;
    json_t *root = json_loads(val_str, 0, &err);
    flux_future_destroy(f);

    if (!root) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] start_tracking_busy_ranks: Failed to parse the jason response.\n");
        return -1;
    }

    // Extract the "value" key object
    json_t *val_obj = json_object_get(root, "value");
    if (!val_obj) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] start_tracking_busy_ranks: The jason response does not have value field.\n");
        json_decref(root);
        return -1;
    }

    // Store the value on rank_count
    if (json_is_string(val_obj)) {
        rank_count = atoi(json_string_value(val_obj));
    } else if (json_is_integer(val_obj)) {
        rank_count = (int)json_integer_value(val_obj);
    } else {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] start_tracking_busy_ranks: The value is neither a string nor an integer.\n"); 
        json_decref(root);
        return -1;
    }
    json_decref(root);

    if (rank_count < 1) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] start_tracking_busy_ranks: Rank count must be greater than 0.\n");
        return -1;
    }

    // Dynamically allocate memory for the busy flags array
    busy_ranks = calloc(rank_count, sizeof(bool));
    if (!busy_ranks) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] start_tracking_busy_ranks: Failed to allocate memory for busy_ranks.\n");
        return -1;
    }

    if (seed_running_jobs(h) != 0) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] start_tracking_busy_ranks: Failed to initialize busy_ranks.\n");
        return -1;
    }

    return 0;

}


// Count the current # of GPUs associated with a given queue (or property)
int count_gpus_for_queue(flux_t *h, const char *target_property)
{
    if (!target_property) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] count_gpu_for_queue: target_property is NULL.\n");
        return -1;
    }

    const char *r_json_str = NULL;
    flux_future_t *f = flux_kvs_lookup(h, NULL, 0, "resource.R");
    
    if (!f || flux_kvs_lookup_get(f, &r_json_str) < 0) {
        if (f) flux_future_destroy(f);
        flux_log(h, LOG_ERR, ">>> [JOBTAP] count_gpu_for_queue: KVS lookup for 'resource.R' failed.\n");
        return -1; 
    }

    if (!r_json_str) {
        flux_future_destroy(f);
        flux_log(h, LOG_ERR, ">>> [JOBTAP] count_gpu_for_queue: KVS lookup returned an empty string for 'resource.R'.\n");
        return -1;
    }

    json_error_t err;
    json_t *root = json_loads(r_json_str, 0, &err);
    flux_future_destroy(f); 

    if (!root) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] count_gpu_for_queue: JSON parse failed at line %d: %s\n", err.line, err.text);
        return -1; 
    }

    // Navigate to execution block
    json_t *execution = json_object_get(root, "execution");
    if (!json_is_object(execution)) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] count_gpu_for_queue: RFC 20 'execution' block missing in resource.R!\n");
        json_decref(root);
        return -1;
    }

    // Check properties map
    json_t *properties = json_object_get(execution, "properties");
    json_t *prop_idset = json_object_get(properties, target_property);
    
    if (!prop_idset || !json_is_string(prop_idset)) {
        //flux_log(h, LOG_ERR, ">>> [JOBTAP] Target property '%s' NOT FOUND in resource.R properties map!", target_property);
        json_decref(root);
        return 0; 
    }

    const char *ranks_idset = json_string_value(prop_idset);
    flux_log(h, LOG_INFO, ">>> [JOBTAP] count_gpu_for_queue: Property '%s' matches rank idset: %s\n", target_property, ranks_idset);

    // Inspect R_lite entries and sum up GPUs
    json_t *r_lite = json_object_get(execution, "R_lite");
    if (!json_is_array(r_lite)) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] count_gpu_for_queue: 'R_lite' array missing in execution block!\n");
        json_decref(root);
        return -1;
    }

    size_t idx;
    json_t *entry;
    int total_gpus = 0;

    json_array_foreach(r_lite, idx, entry) {
        json_t *children = json_object_get(entry, "children");
        if (json_is_object(children)) {
            // Target GPU child key directly
            json_t *gpu_val = json_object_get(children, "gpu");
            if (json_is_string(gpu_val)) {
                const char *range_str = json_string_value(gpu_val);
                int start = 0, end = 0;
                int count = 0;
                if (sscanf(range_str, "%d-%d", &start, &end) == 2) {
                    count = (end - start + 1);
                } else if (sscanf(range_str, "%d", &start) == 1) {
                    count = 1;
                }
                total_gpus += count;
            }
        }
    }

    json_decref(root);
    //flux_log(h, LOG_INFO, ">>> [JOBTAP] count_gpu_for_queue: Total GPU count for property '%s': %d\n", target_property, total_gpus);
    return total_gpus;

}


// Called when a job arrives
static int job_arrival_cb(flux_plugin_t *p, const char *topic, flux_plugin_arg_t *args, void *arg)
{
    json_t *jobspec = NULL;
    flux_jobid_t jobid = 0;
    const char *queue_name = "default";
    int req_nodes = 0;
    int req_cores = 0;
    int req_gpus = 0;

    // Fetch the active Flux handle from the jobtap plugin context
    flux_t *h = flux_jobtap_get_flux(p);
    if (!h) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_arrival_cb: Failed to obtain flux handle from plugin context\n");
        return -1;
    }

    // Unpack jobspec and job ID
    if (flux_plugin_arg_unpack(args, 0, "{s:o, s:I}", "jobspec", &jobspec, "id", &jobid) < 0) {
        if (flux_plugin_arg_unpack(args, 0, "{s:o, s:I}", "jobspec", &jobspec, "jobid", &jobid) < 0) {
            flux_log(h, LOG_ERR, ">>> [JOBTAP] job_arrival_cb: Failed to unpack jobspec.\n");
            return -1;
        }
    }

    if (!jobspec) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_arrival_cb: jobspec is not valid.\n");
        return -1;
    }

    // Retrieve the Queue Option (--queue=NAME)
    json_t *attrs = json_object_get(jobspec, "attributes");
    if (attrs) {
        json_t *system_attr = json_object_get(attrs, "system");
        if (system_attr) {
            json_t *queue_j = json_object_get(system_attr, "queue");
            if (json_is_string(queue_j)) {
                queue_name = json_string_value(queue_j);
            }
        }
    }

    if (strcmp(queue_name, "default") == 0) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_arrival_cb: --queue option is not set for the job.\n");
        return -1;
    }

    // Extract Resource Counts (Nodes, Cores, GPUs)
    json_t *resources = json_object_get(jobspec, "resources");
    if (json_is_array(resources)) {
        size_t index;
        json_t *res_item;
        json_array_foreach(resources, index, res_item) {
            parse_resource_node(res_item, 1, &req_nodes, &req_cores, &req_gpus);
        }
    }

    //flux_log(h, LOG_INFO, "[JOBTAP] job_arrival_cb: Job ID: %ld, Queue: '%s', Nodes: %d, Cores: %d, GPUs: %d\n", (uint64_t)jobid, queue_name, req_nodes, req_cores, req_gpus);

    // Search the queue name in the queue pool
    int queue_idx = -1;
    for (int i = 0; i < track_count; i++) {
        if(strcmp(queues[i].name, queue_name) == 0) {
            queue_idx = i; 
            break;
        }
    }
    if(queue_idx == -1) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_arrival_cb: The queue, selected by the job, does not exist.\n");
        return -1; 
    }

    const char * target_property = queues[queue_idx].property;
    //flux_log(h, LOG_INFO, "[JOBTAP] job_arrival_cb: Queue name %s, propertiy name %s\n", queue_name, target_property);

    // Count the idle GPUs
    int gpu_count = count_gpus_for_queue(h, target_property);
    int idle_gpu_count = gpu_count - queues[queue_idx].active_gpus;
    
    //flux_log(h, LOG_INFO, "[JOBTAP] job_arrival_cb: Idle GPU count in %s: %d out of %d\n", queue_name, idle_gpu_count, gpu_count);


    // Check if a GPU shortage happens:
    if (idle_gpu_count < req_gpus) {
        queues[queue_idx].shortage_counter ++;

        // Check the shortage count:
        if (queues[queue_idx].shortage_counter >= COUNTER_THRESHOLD) {

            // Find an idle rank that does not belongs to the queue
            int target_rank = search_idle_rank(h, queue_name); 
            if (target_rank >= 0 && target_rank < rank_count) {
                // Send a repartitioning request
                flux_log(h, LOG_INFO, "[JOBTAP] job_arrival_cb: Sending a repartitioning message to rank %d\n", target_rank);
                
                flux_future_t *f = flux_rpc_pack(h, "mig-broker-mod.signal", target_rank, FLUX_RPC_NORESPONSE, 
                                                 "{s:s}", "target_property", target_property);

                if (f) {
                    flux_future_destroy(f);
                    queues[queue_idx].shortage_counter = 0;
                } else {
                    flux_log(h, LOG_ERR, ">>> [JOBTAP] job_arrival_cb: Failed to send signal RPC to broker rank %d", target_rank);
                }
            } else {
                flux_log(h, LOG_INFO, "[JOBTAP] job_arrival_cb: No idle rank found\n");
            }
        }
    }

    return 0; 
}


//Called when a job starts running -- used for keeping track of idle/active ranks
//Note, the ranks assigned to a job are unavailable at the enqueue timing.
int job_run_cb(flux_plugin_t *p, const char *topic, flux_plugin_arg_t *args, void *data)
{
    flux_t *h = flux_jobtap_get_flux(p);
    if (!h) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_run_cb: Failed to obtain flux handle from plugin context\n");
        return -1;
    }

    flux_future_t *f = flux_rpc_pack(h, "job-list.list", FLUX_NODEID_ANY, FLUX_RPC_STREAMING,
                                     "{s:i s:[s] s:{s:[s]}}", "max_entries", 0, "attrs", "ranks",
                                     "constraint", "states", "run");

    if (!f) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_run_cb: RPC creation failed: %s\n", strerror(errno));
        return -1;
    }

    const char *response = NULL;

    if (flux_rpc_get(f, &response) < 0) {
        int saved_errno = errno;

        const char *msg = flux_future_has_error(f) ? flux_future_error_string(f) : NULL;

        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_run_cb: RPC failed: errno=%d (%s), detail=%s\n",
                 saved_errno, strerror(saved_errno), msg ? msg : "(no additional error information)");

        flux_future_destroy(f);
        return -1;
    }

    json_error_t error;
    json_t *root = json_loads(response, 0, &error);

    if (!root) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_run_cb: JSON error: %s\n", error.text);
        return -1;
    }

    // Mark the ranks associated with the job as busy in busy_ranks.
    json_t *jobs = json_object_get(root, "jobs");
    json_t *job;
    size_t index;
    json_array_foreach(jobs, index, job) {
        json_t *ranks_json = json_object_get(job, "ranks");

        if (!json_is_string(ranks_json))
            continue;

        const char *ranks_str = json_string_value(ranks_json);

        struct idset *ranks = idset_decode(ranks_str);
        if (!ranks) {
            flux_log(h, LOG_ERR, ">>> [JOBTAP] job_run_cb: Failed to decode ranks: %s\n", ranks_str);
            continue;
        }

        int rank;
        for (rank = idset_first(ranks); rank != IDSET_INVALID_ID; rank = idset_next(ranks, rank)) {
            busy_ranks[rank] = true;
            flux_log(h, LOG_INFO, "[JOBTAP] job_run_cb: Allocated rank: %d\n", rank);
        }

        idset_destroy(ranks);
    }

    return 0;
}


//Called when a job is freed -- used for keeping track of active ranks and GPUs
int job_free_cb(flux_plugin_t *p, const char *topic, flux_plugin_arg_t *args, void *data)
{
    json_t *jobspec = NULL;
    flux_jobid_t jobid = 0;
    const char *queue_name = "default";
    int req_nodes = 0;
    int req_cores = 0;
    int req_gpus = 0;

    flux_t *h = flux_jobtap_get_flux(p);
    if (!h) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_free_cb: Failed to obtain flux handle from plugin context\n");
        return -1;
    }

    if (flux_plugin_arg_unpack(args, 0, "{s:o, s:I}", "jobspec", &jobspec, "id", &jobid) < 0) {
        if (flux_plugin_arg_unpack(args, 0, "{s:o, s:I}", "jobspec", &jobspec, "jobid", &jobid) < 0) {
            flux_log(h, LOG_ERR, ">>> [JOBTAP] job_free_cb: Failed to unpack jobspec.\n");
            return -1;
        }
    }

    if (!jobspec) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_free_cb: jobspec is not valid.\n");
        return -1;
    }

    json_t *attrs = json_object_get(jobspec, "attributes");
    if (attrs) {
        json_t *system_attr = json_object_get(attrs, "system");
        if (system_attr) {
            json_t *queue_j = json_object_get(system_attr, "queue");
            if (json_is_string(queue_j)) {
                queue_name = json_string_value(queue_j);
            }
        }
    }

    if (strcmp(queue_name, "default") == 0) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_free_cb: The queue does not exist.\n");
        return -1;
    }

    // Extract Resource Counts (Nodes, Cores, GPUs)
    json_t *resources = json_object_get(jobspec, "resources");
    if (json_is_array(resources)) {
        size_t index;
        json_t *res_item;
        json_array_foreach(resources, index, res_item) {
            parse_resource_node(res_item, 1, &req_nodes, &req_cores, &req_gpus);
        }
    }

    // Find the matching queue tracker and decrement active GPU allocations
    for (int i = 0; i < track_count; i++) {
        if (strcmp(queues[i].name, queue_name) == 0) {
            queues[i].active_gpus -= req_gpus;
            if (queues[i].active_gpus < 0)
                queues[i].active_gpus = 0;

            flux_log(h, LOG_INFO, "[JOBTAP] job_free_cb: freed GPUs: %d, available GPUs: %d for %s\n",
                     req_gpus, queues[i].active_gpus, queue_name);
            break;
        }
    }

    // Retrieve rank info. 
    flux_future_t *f = flux_rpc_pack(h, "job-list.list", FLUX_NODEID_ANY, FLUX_RPC_STREAMING,
                                     "{s:i s:[s] s:{s:[s]}}", "max_entries", 0, "attrs", "ranks",
                                     "constraint", "states", "inactive");
                                     //"constraint", "states", "cleanup");

    if (!f) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_free_cb: RPC creation failed: %s\n", strerror(errno));
        return -1;
    }

    const char *response = NULL;
    if (flux_rpc_get(f, &response) < 0) {
        int saved_errno = errno;

        const char *msg = flux_future_has_error(f) ? flux_future_error_string(f) : NULL;

        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_free_cb: RPC failed: errno=%d (%s), detail=%s\n",
                 saved_errno, strerror(saved_errno), msg ? msg : "(no additional error information)");

        flux_future_destroy(f);
        return -1;
    }

    json_error_t error;
    json_t *root = json_loads(response, 0, &error);

    if (!root) {
        flux_log(h, LOG_ERR, ">>> [JOBTAP] job_free_cb: JSON error: %s\n", error.text);
        return -1;
    }

   // Mark the ranks associated with the job as idle in busy_ranks.
    json_t *jobs = json_object_get(root, "jobs");
    json_t *job;
    size_t index;
    json_array_foreach(jobs, index, job) {
        json_t *ranks_json = json_object_get(job, "ranks");

        if (!json_is_string(ranks_json))
            continue;

        const char *ranks_str = json_string_value(ranks_json);

        struct idset *ranks = idset_decode(ranks_str);
        if (!ranks) {
            flux_log(h, LOG_ERR, ">>> [JOBTAP] job_free_cb: Failed to decode ranks: %s\n", ranks_str);
            continue;
        }

        int rank;
        for (rank = idset_first(ranks); rank != IDSET_INVALID_ID; rank = idset_next(ranks, rank)) {
            busy_ranks[rank] = false;
            flux_log(h, LOG_INFO, "[JOBTAP] job_free_cb: Deallocated rank: %d\n", rank);
        }

        idset_destroy(ranks);
    }

    return 0;
}


int flux_plugin_init(flux_plugin_t *p)
{
    flux_t *h = flux_jobtap_get_flux(p);

    // Retrieve queue names and required properties (initialize queues[])
    parse_queue_names(h);

    // Setup the mapping of queues to ranks (initialize queues[])
    update_queues_to_ranks_mapping(h);

    // Retrieve the rank count and mark currently busy ranks (initialize rank_count & busy_ranks)
    start_tracking_busy_ranks(h);    

    // Register handler for job validation/arrival
    if (flux_plugin_add_handler(p, "job.validate", job_arrival_cb, NULL) < 0) {
        flux_log(flux_jobtap_get_flux(p), LOG_ERR, ">>> [JOBTAP] flux_plugin_init: Failed to register validate hook");
        return -1;
    }

    // Register handler for job run (to track which ranks are busy) 
    if (flux_plugin_add_handler(p, "job.state.run", job_run_cb, NULL) < 0) {
        flux_log(flux_jobtap_get_flux(p), LOG_ERR, ">>> [JOBTAP] flux_plugin_init: Failed to register run hook");
        return -1;
    }

    // Register handler for job inactive 
    if (flux_plugin_add_handler(p, "job.state.inactive", job_free_cb, NULL) < 0) {
    //if (flux_plugin_add_handler(p, "job.state.cleanup", job_free_cb, NULL) < 0) {
        flux_log(flux_jobtap_get_flux(p), LOG_ERR, ">>> [JOBTAP] flux_plugin_init: Failed to register inactive hook");
        return -1;
    }

    return 0;
}

void mig_reconf_destroy(flux_plugin_t *p)
{
    if (busy_ranks) {
        free(busy_ranks);
    }
}
