const form = document.getElementById("login");
const error = document.getElementById("error");
form.addEventListener("submit", async (event) => {
  event.preventDefault();
  const button = form.querySelector("button");
  button.disabled = true;
  error.hidden = true;
  try {
    const reply = await fetch("api/login", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(Object.fromEntries(new FormData(form))),
    });
    if (reply.ok) return location.reload();
    error.textContent = (await reply.json()).error;
  } catch {
    error.textContent = "无法连接服务器";
  }
  error.hidden = false;
  button.disabled = false;
  form.password.select();
});
