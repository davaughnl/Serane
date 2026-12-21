from cart import calc_total


def make_receipt(items):
    lines = [f"{item['qty']} x {item['name']}" for item in items]
    lines.append(f"TOTAL: {calc_total(items):.2f}")
    return "\n".join(lines)
