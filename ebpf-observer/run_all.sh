#!/bin/bash
# Compile, then run every workload / IPC / role with the observer, then plot.
# Output: results/*.json and results/plots/. report-artefacts/ is never written.
set -euo pipefail
cd "$(dirname "$0")"
sudo -v

for workload in market-data cpu-intensive io-intensive; do
	for ipc in shm unix net; do
		for role in consumer producer; do
			./run.sh "$workload" "$ipc" "$role" # builds first, then runs
		done
	done
done

if python3 -c 'import matplotlib' 2>/dev/null; then
	./plot_results.py
else
	echo "Plots skipped: install python3-matplotlib, then run ./plot_results.py" >&2
fi
