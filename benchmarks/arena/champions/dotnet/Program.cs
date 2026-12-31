var builder = WebApplication.CreateSlimBuilder(args);
builder.Logging.ClearProviders();
var app = builder.Build();
app.MapGet("/plaintext", () => "Hello, World!");
app.MapGet("/json", () => new { message = "Hello, World!" });
app.Run("http://127.0.0.1:" + Environment.GetEnvironmentVariable("PORT"));
