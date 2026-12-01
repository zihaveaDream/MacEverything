#pragma once
#include <dispatch/dispatch.h>

inline dispatch_queue_t searchDispatchQueue() {
#ifdef __APPLE__
    return dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
#else
    // Linux libdispatch provides priority queues, without Apple's QoS classes.
    return dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_HIGH, 0);
#endif
}
