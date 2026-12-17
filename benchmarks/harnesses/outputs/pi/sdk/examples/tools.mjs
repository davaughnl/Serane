import { serveTools } from "libpikachu";

await serveTools({
  lookup: {
    description: "Look up a product's price by SKU.",
    inputSchema: {
      type: "object",
      properties: { sku: { type: "string" } },
      required: ["sku"]
    },
    run({ sku }) {
      if (typeof sku !== "string") throw new Error("Expected a string SKU");
      return sku === "A42" ? "$19.95" : "Unknown product";
    }
  }
});
