package main

import (
	"os"
	"runtime"
	"strconv"

	"github.com/gofiber/fiber/v2"
)

func main() {
	port := os.Getenv("PORT")
	if port == "" {
		port = "8080"
	}
	if t, err := strconv.Atoi(os.Getenv("THREADS")); err == nil && t > 0 {
		runtime.GOMAXPROCS(t)
	}

	app := fiber.New(fiber.Config{
		Prefork:               false,
		DisableStartupMessage: true,
		ServerHeader:          "",
		DisableDefaultDate:    true,
	})

	app.Get("/plaintext", func(c *fiber.Ctx) error {
		c.Set(fiber.HeaderContentType, "text/plain; charset=utf-8")
		return c.SendString("Hello, World!")
	})

	app.Get("/json", func(c *fiber.Ctx) error {
		c.Set(fiber.HeaderContentType, "application/json")
		return c.SendString(`{"message":"Hello, World!"}`)
	})

	_ = app.Listen("127.0.0.1:" + port)
}
