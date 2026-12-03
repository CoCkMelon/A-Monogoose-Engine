#include "ame/fs.h"
#include <stdio.h>
static int called, result;
static void done(int ok, void *p) { (void)p; called++; result=ok; }
int main(void) { ame_fs_sync(done, NULL); if(called != 1 || result != 0) return 1; puts("no IDBFS: failure callback as expected"); return 0; }
