from receipt import make_receipt

items = [
    {"name": "pen", "price": 9.99, "qty": 1},
    {"name": "notebook", "price": 10.0, "qty": 2},
]

print(make_receipt(items))
