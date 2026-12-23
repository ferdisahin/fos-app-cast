#ifndef FOS_CAST_H
#define FOS_CAST_H

/* What the program and the video sink inside UxPlay share. */
#define CAST_SHOWN 5        /* Descriptor in UxPlay where the numbers of shown pictures arrive, one int32_t each. */
#define CAST_SINK_SLOTS 12  /* Numbers of buffers below this belong to the sink, the others to the program. */

#endif
