/* ame-next — the OPTIONAL game hooks' default implementations (#134 P2).
 *
 * One hook per file, and that is load-bearing: these live in an ARCHIVE
 * (ame_hook_defaults.a), and an archive member is pulled in whole when any
 * of its symbols is still undefined at link time. With one member per
 * hook, a game's own definition (its object files) always wins over the
 * member - on ELF AND on COFF alike - while a hook the game omits is
 * supplied here. A combined member would collide the moment a game
 * defined some hooks and omitted another (text_pad defines app_event and
 * omits app_quit).
 *
 * Why not __attribute__((weak))? x86_64 MinGW/COFF emits the weak
 * definition as a decorated COMDAT symbol and leaves the plain name
 * unresolved, so the fallback never links there (proven in the #251
 * review, 7465190052 item 6): strong game definitions linked fine, only
 * the fallback was unusable - and every example but one omits app_event.
 * The archive member is the mechanism that works on both object formats.
 */
