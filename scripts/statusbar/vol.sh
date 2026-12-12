#!/bin/sh
# Mouse and legacy dwm key bindings share the native controller.
dir=$(CDPATH='' cd -- "$(dirname -- "$0")/../utils/sound" && pwd) || exit 1
case "${BUTTON:-}" in
  1) exec "$dir/audioctl" mute --pointer ;;
  2) exec "$dir/audioctl" panel devices ;;
  3) exec "$dir/audioctl" panel apps ;;
  4) exec "$dir/audioctl" adjust 1 --pointer ;;
  5) exec "$dir/audioctl" adjust -1 --pointer ;;
esac
case "${1:-}" in
  change)
    case "${2:-}" in
      0) exec "$dir/audioctl" mute ;;
      *) exec "$dir/audioctl" adjust "$2" ;;
    esac ;;
  *) exec "$dir/audioctl" panel apps ;;
esac
