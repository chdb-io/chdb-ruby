#ifndef CHDB_SCALAR_FUNCTION_H
#define CHDB_SCALAR_FUNCTION_H

void init_scalar_function();

// Lets go of the Ruby objects of the functions chDB destroyed since the last
// call. With the GVL.
void scalar_function_release_dropped();

#endif
