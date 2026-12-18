# awk -v a="2026-11-10 20:35:55" -v b="2026-11-10 20:36:16" -f win.awk log: lines of `log show --style compact` in [a,b], with continuation lines
/^20[0-9][0-9]-[0-9][0-9]-[0-9][0-9] / { t = $1 " " substr($2,1,8); keep = (t >= a && t <= b) }
keep { print }
