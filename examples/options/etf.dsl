edition!(2026)

time { return adaptive(time, time - time' - 500) }

turnover {
    dv = volume - volume'
    da = turnover - turnover'
    @k = median(round(da / (last_price * dv)))
    return adaptive(turnover, da - trunc(last_price * dv * @k, scaleof(turnover)))
}

// 一档单独读写。二至五档在前一帧找相邻价位，同价沿用原挂量。
depth(x, p, prices, nexts, tick) {
    at = find_nonzero(prices', p)
    guess = get(nexts', at, minimize!(p + tick, x', p'))
    return adaptive(x, x - guess)
}

size(q, p, prices, sizes) {
    prev = get(sizes', find_nonzero(prices', p), 0)
    return zstd(minimize!(byteplane(zigzag(q - prev)), sparse(zigzag(q - q'))))
}

{
    prices = [ask_price1, ask_price2, ask_price3, ask_price4, ask_price5]
    nexts = [ask_price2, ask_price3, ask_price4, ask_price5]
    sizes = [ask_volume1, ask_volume2, ask_volume3, ask_volume4, ask_volume5]
    tick = trunc(1 / 10000, scaleof(ask_price1))
    ask_price2 { return depth(ask_price2, ask_price1, prices, nexts, tick) }
    ask_price3 { return depth(ask_price3, ask_price2, prices, nexts, tick) }
    ask_price4 { return depth(ask_price4, ask_price3, prices, nexts, tick) }
    ask_price5 { return depth(ask_price5, ask_price4, prices, nexts, tick) }
    ask_volume2 { return size(ask_volume2, ask_price2, prices, sizes) }
    ask_volume3 { return size(ask_volume3, ask_price3, prices, sizes) }
    ask_volume4 { return size(ask_volume4, ask_price4, prices, sizes) }
    ask_volume5 { return size(ask_volume5, ask_price5, prices, sizes) }
}

{
    prices = [bid_price1, bid_price2, bid_price3, bid_price4, bid_price5]
    nexts = [bid_price2, bid_price3, bid_price4, bid_price5]
    sizes = [bid_volume1, bid_volume2, bid_volume3, bid_volume4, bid_volume5]
    tick = -trunc(1 / 10000, scaleof(bid_price1))
    bid_price2 { return depth(bid_price2, bid_price1, prices, nexts, tick) }
    bid_price3 { return depth(bid_price3, bid_price2, prices, nexts, tick) }
    bid_price4 { return depth(bid_price4, bid_price3, prices, nexts, tick) }
    bid_price5 { return depth(bid_price5, bid_price4, prices, nexts, tick) }
    bid_volume2 { return size(bid_volume2, bid_price2, prices, sizes) }
    bid_volume3 { return size(bid_volume3, bid_price3, prices, sizes) }
    bid_volume4 { return size(bid_volume4, bid_price4, prices, sizes) }
    bid_volume5 { return size(bid_volume5, bid_price5, prices, sizes) }
}
