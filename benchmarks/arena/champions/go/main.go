package main

import (
 "encoding/json"
 "log"
 "net/http"
 "os"
 "github.com/gofiber/fiber/v2"
 "github.com/gin-gonic/gin"
 "github.com/valyala/fasthttp"
)

type Message struct { Message string `json:"message"` }
const hello = "Hello, World!"
func encode() []byte {
 b, err := json.Marshal(Message{hello})
 if err != nil { panic(err) }
 return b
}
func main() {
 addr := "127.0.0.1:"+os.Getenv("PORT")
 switch os.Args[1] {
 case "fasthttp":
  log.Fatal(fasthttp.ListenAndServe(addr, func(c *fasthttp.RequestCtx){
   switch string(c.Path()){
   case "/json": c.SetContentType("application/json"); c.SetBody(encode())
   case "/plaintext": c.SetContentType("text/plain"); c.SetBodyString(hello)
   default: c.NotFound()
   }
  }))
 case "Fiber":
  app := fiber.New(fiber.Config{DisableStartupMessage:true})
  app.Get("/json",func(c *fiber.Ctx) error { return c.JSON(Message{hello}) })
  app.Get("/plaintext",func(c *fiber.Ctx) error { return c.SendString(hello) })
  log.Fatal(app.Listen(addr))
 case "Gin":
  gin.SetMode(gin.ReleaseMode)
  app:=gin.New()
  app.GET("/json",func(c *gin.Context){ c.JSON(200, Message{hello}) })
  app.GET("/plaintext",func(c *gin.Context){ c.String(200, hello) })
  log.Fatal(app.Run(addr))
 case "net-http":
  mux:=http.NewServeMux()
  mux.HandleFunc("/json",func(w http.ResponseWriter,r *http.Request){
   w.Header().Set("Content-Type","application/json")
   w.Write(encode())
  })
  mux.HandleFunc("/plaintext",func(w http.ResponseWriter,r *http.Request){
   w.Header().Set("Content-Type","text/plain")
   w.Write([]byte(hello))
  })
  log.Fatal(http.ListenAndServe(addr,mux))
 }
}
