var builder = WebApplication.CreateSlimBuilder(args);
builder.Logging.ClearProviders();
var app = builder.Build();
app.MapGet("/plaintext", () => "Hello, World!");
app.MapGet("/json", () => Results.Bytes(
    System.Text.Json.JsonSerializer.SerializeToUtf8Bytes(new { message = "Hello, World!" }),
    "application/json"));
app.Run("http://127.0.0.1:" + Environment.GetEnvironmentVariable("PORT"));
