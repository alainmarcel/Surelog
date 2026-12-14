 ../../../tests/create_batch_script.tcl  ext=.v,.sv batch=batch.txt options="-parse -nonote -noinfo -nouhdm -timescale=1ns/1ns"
# The cases run as six tests, GoogleSet1Of6 .. GoogleSet6Of6, one per CI
# regression shard: deal batch.txt round-robin into batch1.txt .. batch6.txt.
rm -f batch[1-6].txt
awk '{ print > ("batch" (((NR - 1) % 6) + 1) ".txt") }' batch.txt
rm -f batch.txt
