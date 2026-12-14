#!/bin/bash
# Per test: the ANTLR parse time (what -rdparser off spends, from a
# check-mode run) against what -rdparser on spent (from an on-mode run with
# SURELOG_RDPARSER_LOG=1: the RD parse, plus ANTLR for a file it declined).
# Without an on-mode run, "on" is estimated from the check-mode log.
# usage: scripts/rdtime.sh <check-mode out dir> [<on-mode out dir>]
check=$1
on=$2
for t in $(ls "$check"); do
  [ -f "$check/$t/rd.log" ] || continue
  off=$(awk '$1=="RDCHECK"{for(i=1;i<=NF;i++) if($i~/^antlr=/) A+=substr($i,7)} END{printf "%.2f", A}' "$check/$t/rd.log")
  if [ -n "$on" ] && [ -f "$on/$t/rd.log" ]; then
    awk -v t="$t" -v off="$off" '$1=="RDPARSE"{for(i=1;i<=NF;i++){if($i~/^antlr=/)S+=substr($i,7); if($i~/^rd=/)S+=substr($i,4)} c[$2]++}
      END{s=""; for(k in c) s=s" "k"="c[k]; printf "%-22s off=%7.2f on=%7.2f ratio=%5.2f%s\n", t, off, S, (off>0?S/off:0), s}' "$on/$t/rd.log"
  else
    awk -v t="$t" '$1=="RDCHECK"{a=0;r=0;for(i=1;i<=NF;i++){if($i~/^antlr=/)a=substr($i,7); if($i~/^rd=/)r=substr($i,4)}
        A+=a; on+=r; if($2!="SAME") {on+=a; rj+=r} c[$2]++}
      END{s=""; for(k in c) s=s" "k"="c[k]; printf "%-22s off=%7.2f on~%7.2f ratio=%5.2f (rd on rejected files %.2f)%s\n", t, A, on, (A>0?on/A:0), rj, s}' "$check/$t/rd.log"
  fi
done
