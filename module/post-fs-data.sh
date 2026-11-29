#!/system/bin/sh

module_dir=${0%/*}
[ "$module_dir" != "$0" ] || module_dir=.
sh "$module_dir/service.sh" --bootstrap
