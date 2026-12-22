import { mount } from "svelte";
import "../app.css";
import App from "./App.svelte";
import { app } from "../lib/state.svelte.ts";

app.name = "Elixcon Light Node";
app.noun = "node";

export default mount(App, { target: document.getElementById("app")! });
