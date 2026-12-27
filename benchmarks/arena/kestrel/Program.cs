var port = Environment.GetEnvironmentVariable("PORT") ?? "8080";
var builder = WebApplication.CreateBuilder(args);
builder.Logging.ClearProviders();
builder.WebHost.UseUrls($"http://127.0.0.1:{port}");
builder.WebHost.ConfigureKestrel(options =>
{
    options.AddServerHeader = false;
});

var app = builder.Build();
app.MapGet("/plaintext", () => Results.Text("Hello, World!", "text/plain; charset=utf-8"));
app.MapGet("/json", () => Results.Json(new Message("Hello, World!")));
app.Run();

record Message(string message);
