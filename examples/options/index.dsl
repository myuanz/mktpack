edition!(2026)

time { return adaptive(time, time - time' - 500) }

turnover {
    dv = volume - volume'
    da = turnover - turnover'
    @k = median(round(da / (last_price * dv)))
    return adaptive(turnover, da - trunc(last_price * dv * @k, scaleof(turnover)))
}
